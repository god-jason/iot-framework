/*
 * stm32_rtos.c - RTOS 的 Cortex-M 移植层（参考实现）
 *
 * 适用 Cortex-M3/M4/M7（ARMv7-M）。任务使用 PSP，内核/异常使用 MSP。
 *
 * 编译期契约：ros_task.h 中的静态断言保证 ros_task_t.stack_ptr 位于偏移 0，
 * 本文件的汇编直接用 [tcb] 读写栈指针；布局变化会导致编译失败而非运行时错乱。
 *
 * 两条切换路径：
 *   1) 任务上下文主动切换（阻塞/让出/退出）：
 *      ros_port_switch() 保存 r4-r11 与 PSP，屏蔽中断完成寄存器交换；
 *   2) 中断抢占（ISR 唤醒高优先级任务或时间片耗尽）：
 *      ros_port_request_switch() 置位 PendSV，PendSV 全程关中断调用
 *      ros_sched_from_isr() 选出下一个任务后恢复其上下文。
 *
 * 临界区使用 PRIMASK 保存/恢复 + 嵌套计数：
 *   保存最外层进入时的 PRIMASK，退出到最外层时原样恢复，
 *   因此在中断上下文中嵌套调用也不会误开中断。
 *
 * 本文件只由 src/platforms/stm32 目标在交叉编译时编入，不再做宏门控。
 */

#include "ros.h"
#include "common.h"
#include "hal.h"

#include <stdint.h>

/* ------------------------- Cortex-M 内核寄存器 ------------------------- */

#define ROS_SCB_ICSR            (*(volatile uint32_t *)0xE000ED04UL)
#define ROS_SCB_ICSR_PENDSVSET  (1UL << 28)
#define ROS_SCB_SHPR3           (*(volatile uint32_t *)0xE000ED20UL)
#define ROS_PENDSV_PRIO_LOWEST  (0xFFUL << 16)   /* PendSV 设为最低优先级 */

/* FPU：CPACR 使能位与 FPCCR（惰性压栈控制） */
#define ROS_SCB_CPACR           (*(volatile uint32_t *)0xE000ED88UL)
#define ROS_CPACR_FPU_FULL      (0xFUL << 20)    /* CP10/CP11 全访问 */
#define ROS_FPU_FPCCR           (*(volatile uint32_t *)0xE000EF34UL)
#define ROS_FPU_FPCCR_ASPEN     (1UL << 31)      /* 异常入口自动保存 FP 上下文 */

/* DWT 周期计数器：trace 的 µs 时间源（Cortex-M3/M4/M7 均有） */
#define ROS_DEMCR               (*(volatile uint32_t *)0xE000EDFCUL)
#define ROS_DEMCR_TRCENA        (1UL << 24)
#define ROS_DWT_CTRL            (*(volatile uint32_t *)0xE0001000UL)
#define ROS_DWT_CYCCNT          (*(volatile uint32_t *)0xE0001004UL)
#define ROS_DWT_CTRL_CYCCNTENA  (1UL << 0)

/* SysTick：tickless 用同一个定时器做长睡眠唤醒，无需额外低功耗外设 */
#define ROS_SYSTICK_CTRL        (*(volatile uint32_t *)0xE000E010UL)
#define ROS_SYSTICK_LOAD        (*(volatile uint32_t *)0xE000E014UL)
#define ROS_SYSTICK_VAL         (*(volatile uint32_t *)0xE000E018UL)

#ifndef ROS_TRACE_CLOCK_HZ
#define ROS_TRACE_CLOCK_HZ      72000000UL      /* SYSCLK，按板级时钟覆盖 */
#endif
#ifndef ROS_SYSTICK_CLOCK_HZ
#define ROS_SYSTICK_CLOCK_HZ    ROS_TRACE_CLOCK_HZ
#endif

static volatile uint32_t s_tickless_active;
static volatile uint32_t s_tickless_expired;
static volatile uint32_t s_tickless_frac;   /* 不足 1 tick 的周期余量 */

static volatile uint32_t s_critical_nesting;
static uint32_t s_critical_primask;

/*
 * µs 单调时间戳（覆盖 ros_trace.c 的 weak 默认实现）。
 * 首次调用惰性启用 DWT->CYCCNT；CYCCNT 约 59.6s 回绕，
 * 换算成 µs 后是 32 位 µs（约 71 分钟），主机侧按单调递增处理。
 */
uint32_t ros_port_trace_time_us(void)
{
    uint32_t hz_per_us = ROS_TRACE_CLOCK_HZ / 1000000UL;

    if ((ROS_DWT_CTRL & ROS_DWT_CTRL_CYCCNTENA) == 0U) {
        ROS_DEMCR |= ROS_DEMCR_TRCENA;
        ROS_DWT_CYCCNT = 0U;
        ROS_DWT_CTRL |= ROS_DWT_CTRL_CYCCNTENA;
    }
    if (hz_per_us == 0U) {
        hz_per_us = 1U;
    }
    return ROS_DWT_CYCCNT / hz_per_us;
}

/* ------------------------- 临界区（PRIMASK） ------------------------- */

static inline uint32_t ros_irq_save(void)
{
    uint32_t primask;

    __asm volatile ("mrs %0, primask" : "=r" (primask) :: "memory");
    __asm volatile ("cpsid i" ::: "memory");
    return primask;
}

static inline void ros_irq_restore(uint32_t primask)
{
    /* 只有进入前中断是打开的，才在退出时重新打开 */
    if ((primask & 1U) == 0U) {
        __asm volatile ("cpsie i" ::: "memory");
    }
}

void ros_port_init(void)
{
    s_critical_nesting = 0U;
    s_critical_primask = 0U;

    /* PendSV 设为最低优先级，保证不会打断其它 ISR */
    ROS_SCB_SHPR3 |= ROS_PENDSV_PRIO_LOWEST;

    /*
     * 关闭 FPU 惰性压栈（LSPEN=0，保留 ASPEN）：
     * 异常入口立即把 s0-s15/FPSCR 完整写入扩展帧，帧长度确定；
     * 否则惰性状态（LSPACT）跨任务切换会与每个任务保存的
     * EXC_RETURN 不一致，导致返回时弹栈错位。
     * 仅在 CPACR 已使能 FPU 时写 FPCCR（M3 无 FPU，地址不可写）。
     */
    if ((ROS_SCB_CPACR & ROS_CPACR_FPU_FULL) == ROS_CPACR_FPU_FULL) {
        ROS_FPU_FPCCR = ROS_FPU_FPCCR_ASPEN;
    }
}

void ros_port_critical_enter(void)
{
    uint32_t primask = ros_irq_save();

    if (s_critical_nesting == 0U) {
        s_critical_primask = primask;   /* 只记录最外层状态 */
    }
    s_critical_nesting++;
}

void ros_port_critical_exit(void)
{
    if (s_critical_nesting > 0U) {
        s_critical_nesting--;
    }

    if (s_critical_nesting == 0U) {
        ros_irq_restore(s_critical_primask);
    }
}

void ros_port_fatal_halt(void)
{
    /* 关中断并停机，保留现场便于调试器连接 */
    __asm volatile ("cpsid i" ::: "memory");
    for (;;) {
    }
}

bool ros_port_in_isr(void)
{
    uint32_t ipsr;

    __asm volatile ("mrs %0, ipsr" : "=r" (ipsr) :: "memory");
    return (ipsr & 0x1FFUL) != 0U;   /* 异常号 0 = 线程模式 */
}

/* ------------------------- 任务栈与上下文 ------------------------- */

/* 任务入口返回后跳到这里退出任务 */
__attribute__((naked)) static void ros_task_trampoline(void)
{
    __asm volatile(
        "bl  ros_task_exit   \n"
        "b   .                \n"
    );
}

int ros_port_stack_init(ros_task_t *task)
{
    uint8_t *top;
    uint32_t *sp;
    int i;

    if (task == NULL || task->stack_mem == NULL ||
        task->stack_size < (16U * sizeof(uint32_t))) {
        return ROS_INVALID_PARAM;
    }

    top = (uint8_t *)task->stack_mem + task->stack_size;
    sp = (uint32_t *)((uintptr_t)top & ~7UL);   /* 8 字节对齐 */

    /* 硬件异常返回帧（高地址 → 低地址） */
    *--sp = 0x01000000UL;                   /* xPSR（Thumb 位） */
    *--sp = (uint32_t)task->entry;          /* PC */
    *--sp = (uint32_t)ros_task_trampoline;  /* LR */
    *--sp = 0UL;                            /* R12 */
    *--sp = 0UL;                            /* R3 */
    *--sp = 0UL;                            /* R2 */
    *--sp = 0UL;                            /* R1 */
    *--sp = (uint32_t)task->arg;            /* R0 */

    /* 软件保存的寄存器 r4-r11 */
    for (i = 0; i < 8; i++) {
        *--sp = 0UL;
    }

    task->stack_ptr = sp;
    /* 新建任务未使用过 FPU：栈上是基本帧，按 0xFFFFFFFD 返回 */
    task->exc_return = 0xFFFFFFFDUL;
    return ROS_OK;
}

void ros_port_stack_deinit(ros_task_t *task)
{
    /* Cortex-M 的上下文保存在任务栈内，随任务栈一起释放，无独立资源；
     * 栈释放前先解除 MPU 守护，否则该 region 会一直指向已回收的地址。 */
#if ROS_USE_STACK_GUARD
    if (task != NULL) {
        ros_port_stack_unguard(task->stack_mem);
    }
#else
    (void)task;
#endif
}

#if ROS_USE_STACK_GUARD
/* 编译期保证内核预留的守护区与 HAL 的 MPU region 大小一致 */
typedef char ros_stack_guard_size_mismatch[
    (ROS_STACK_GUARD_SIZE == HAL_MPU_GUARD_SIZE) ? 1 : -1];

int ros_port_stack_guard(void *stack_base)
{
    return (hal_mpu_guard_stack(stack_base) == HAL_OK) ? ROS_OK : ROS_ERROR;
}

void ros_port_stack_unguard(void *stack_base)
{
    (void)hal_mpu_unguard_stack(stack_base);
}
#endif

/*
 * 首个任务的栈指针，由 SVC_Handler 读取。必须是全局符号：
 * naked 汇编用 movw/movt 取地址，不依赖 literal pool。
 */
void *ros_first_task_sp = NULL;

/*
 * 启动第一个任务：触发 SVC，在异常上下文中切换到 PSP 并异常返回。
 * 不能用线程模式下的 `bx 0xFFFFFFFD` —— EXC_RETURN 只在 Handler 模式有效，
 * 在线程模式执行会直接触发 HardFault。
 */
void ros_port_start_first(ros_task_t *task)
{
    ros_first_task_sp = task->stack_ptr;
    __asm volatile ("svc #0" ::: "memory");
    for (;;) {
        /* SVC 异常返回后已进入任务上下文，不会回到这里 */
    }
}

/*
 * SVC_Handler：恢复首个任务的 r4-r11，令 PSP 指向其硬件异常帧，
 * 再以 EXC_RETURN=0xFFFFFFFD 返回线程模式（使用 PSP），
 * 由硬件自动弹出 r0-r3/r12/lr/PC/xPSR 跳入任务入口。
 */
__attribute__((weak, naked)) void SVC_Handler(void)
{
    __asm volatile(
        "tst   lr, #4                       \n"   /* bit2=0：来自 MSP（首个任务启动） */
        "beq   1f                           \n"
        /* 任务上下文切换：r0=from，r1=to（ros_port_switch 入参，硬件未破坏） */
        "mrs   r2, psp                      \n"
        "stmdb r2!, {r4-r11}                \n"   /* 补存旧任务 r4-r11 */
        "str   r2, [r0]                     \n"   /* from->stack_ptr = r2 */
        "str   lr, [r0, #4]                 \n"   /* from->exc_return：本次压栈的帧类型 */
        "ldr   r2, [r1]                     \n"   /* r2 = to->stack_ptr */
        "ldr   r3, [r1, #4]                 \n"   /* r3 = to->exc_return（目标任务的帧类型） */
        /* 切栈完成：解除“切换进行中”标记，允许 PendSV 再次抢占 */
        "movw  r12, #:lower16:ros_switch_pending \n"
        "movt  r12, #:upper16:ros_switch_pending \n"
        "movs  r0, #0                        \n"
        "strb  r0, [r12]                     \n"
        "ldmia r2!, {r4-r11}                \n"
        "msr   psp, r2                      \n"   /* PSP 指向目标任务硬件帧 */
        "mov   lr, r3                        \n"   /* 用目标任务自己的 EXC_RETURN */
        "bx    lr                           \n"
        "1:                                 \n"
        "movw  r0, #:lower16:ros_first_task_sp \n"
        "movt  r0, #:upper16:ros_first_task_sp \n"
        "ldr   r0, [r0]                       \n"
        "ldmia r0!, {r4-r11}                  \n"
        "msr   psp, r0                        \n"
        "mov   r1, #2                         \n"
        "msr   control, r1                   \n"   /* 线程模式改用 PSP */
        "isb                                  \n"
        "movw  r1, #0xFFFD                    \n"
        "movt  r1, #0xFFFF                    \n"
        "mov   lr, r1                         \n"   /* EXC_RETURN */
        "bx    lr                             \n"
    );
}

/*
 * 任务上下文主动切换。
 * 线程模式无法用 EXC_RETURN 弹栈，因此统一走 SVC：
 * SVC 入口已由硬件把 r0-r3/r12/lr/pc/xPSR 压到当前任务（PSP）栈上，
 * 处理函数再补存 r4-r11，即与 PendSV 保存的上下文完全一致；
 * 恢复目标任务后直接 bx lr（EXC_RETURN=0xFFFFFFFD）弹其硬件帧。
 */
__attribute__((naked)) void ros_port_switch(ros_task_t *from, ros_task_t *to)
{
    (void)from;
    (void)to;
    /*
     * 任务被重新调度回来时从 svc 的下一条指令继续执行。必须显式 bx lr：
     * LR 已由异常返回恢复为调用点返回地址，否则会"落"进紧随其后的函数，
     * 完全依赖链接顺序（且会额外置一次 PendSV）。
     */
    __asm volatile("svc #0\n\tbx lr" ::: "memory");
}

void ros_port_return(void)
{
    /* 单片机端 ros_stop 不返回，这里只占位 */
    for (;;) {
    }
}

/* ------------------------- 抢占（PendSV） ------------------------- */

void ros_port_request_switch(void)
{
    ROS_SCB_ICSR = ROS_SCB_ICSR_PENDSVSET;
}

/*
 * PendSV：全程屏蔽中断，保存被打断任务的 r4-r11 与 PSP，
 * 调用 ros_sched_from_isr() 选择下一个任务，再恢复其上下文。
 * 因此 ros_sched_from_isr() 不再自行开关临界区（避免异常中途 cpsie i
 * 导致 PendSV 被嵌套、PSP 半成品状态被别的 ISR 看到）。
 * 硬件在异常返回时自动弹出 r0-r3/r12/lr/pc/xPSR。
 */
__attribute__((weak, naked)) void PendSV_Handler(void)
{
    __asm volatile(
        "tst   lr, #4                       \n"   /* EXC_RETURN bit2=0：被打断的是 MSP 上下文 */
        "beq   2f                           \n"   /* 首个任务尚未启动（PSP 未建立）：忽略切换 */
        "cpsid i                            \n"
        /*
         * 任务上下文正在执行“已改账本、尚未切栈”的窗口（pick 之后到 SVC 之前）：
         * 此刻 ros_current_task 已指向新任务，但 PSP 仍是旧任务的。若在这里保存
         * 上下文，会把旧任务的栈记到新任务账上，导致账本与栈永久错位。
         * 让路即可：紧随其后的 SVC 会完成这次切换，被唤醒的高优先级任务
         * 由下一个 tick（1ms）重新触发抢占。
         */
        "movw  r0, #:lower16:ros_switch_pending \n"
        "movt  r0, #:upper16:ros_switch_pending \n"
        "ldrb  r0, [r0]                     \n"
        "cbz   r0, 3f                       \n"
        "cpsie i                            \n"
        "bx    lr                           \n"
        "3:                                 \n"
        "mrs   r1, psp                      \n"
        "stmdb r1!, {r4-r11}                \n"   /* 保存到被打断任务的栈 */

        "movw  r2, #:lower16:ros_current_task \n"
        "movt  r2, #:upper16:ros_current_task \n"
        "ldr   r2, [r2]                     \n"   /* r2 = 被打断的任务 */
        "str   r1, [r2]                     \n"   /* task->stack_ptr = r1 */
        "str   lr, [r2, #4]                 \n"   /* task->exc_return：被打断时的帧类型 */

        "push  {r2, lr}                     \n"   /* 保护 lr 与当前任务指针 */
        "bl    ros_sched_from_isr           \n"   /* 返回下一个任务或 NULL */
        "pop   {r2, lr}                     \n"

        "cmp   r0, #0                       \n"
        "bne   1f                           \n"
        "mov   r0, r2                       \n"   /* 不切换：恢复当前任务 */
        "1:                                 \n"
        "ldr   r2, [r0, #4]                 \n"   /* 目标任务的 EXC_RETURN */
        "ldr   r0, [r0]                     \n"   /* r0 = task->stack_ptr */
        "ldmia r0!, {r4-r11}                \n"
        "msr   psp, r0                      \n"
        "cpsie i                            \n"
        "mov   lr, r2                       \n"   /* 按目标任务帧类型弹栈 */
        "2:                                 \n"
        "bx    lr                           \n"
    );
}

/* Cube HAL 构建时，HAL_GetTick()/HAL_Delay() 依赖 SysTick 递增时基 */
#if defined(USE_HAL_DRIVER)
extern void HAL_IncTick(void);
#endif

/*
 * SysTick 默认处理：推进 tick。tick 内部会在时间片耗尽或
 * ros_task_wake() 唤醒高优先级任务时调用 ros_port_request_switch()。
 * 工程若已有 SysTick_Handler，本弱符号被覆盖（需自行调用 ros_tick()）。
 */
__attribute__((weak)) void SysTick_Handler(void)
{
#if defined(USE_HAL_DRIVER)
    HAL_IncTick();
#endif
    if (s_tickless_active) {
        /* 长睡眠到期：只置标志，由 ros_port_idle_timeout() 统一补偿 tick */
        s_tickless_expired = 1U;
        return;
    }
    ros_tick();
}

/* ------------------------- 空闲 ------------------------- */

void ros_port_idle(void)
{
    __asm volatile ("wfi");
}

/* 单调毫秒时钟：MCU 端 tick 本身就是 1ms 墙钟 */
uint32_t ros_port_now_ms(void)
{
    return ros_tick_get();
}

/*
 * tickless 空闲：把 SysTick 从 1ms 周期临时改成 ms 毫秒的一次性唤醒，
 * 进入 WFI；唤醒后按实际经过时间一次性补偿内核 tick。
 *
 * 两种唤醒来源：
 *   - SysTick 到期：SysTick_Handler 只置 s_tickless_expired，补偿 sleep_ms；
 *   - 其它外设中断提前唤醒：读 SysTick->VAL 算出已过去的 tick，按实际值补偿。
 * 补偿统一走 ros_tick_increment(elapsed)，到期任务、软件定时器、
 * 时间片轮转与抢占请求都会在一次调用里被正确处理。
 *
 * 约束：SysTick_Handler 需使用本文件的弱实现（或在自己的实现里转发标志），
 * 且 ROS_SYSTICK_CLOCK_HZ 必须与板级 SysTick 时钟一致。
 */
void ros_port_idle_timeout(uint32_t ms)
{
    uint32_t ticks_per_ms = ROS_SYSTICK_CLOCK_HZ / 1000UL;
    uint32_t sleep_ms;
    uint32_t max_ms;
    uint32_t load;
    uint32_t val;
    uint32_t need;
    uint32_t progressed;
    uint32_t elapsed;
    uint32_t latest;

    if (ticks_per_ms == 0U) {
        ticks_per_ms = 1U;
    }

    sleep_ms = ((ms == 0U) || (ms == UINT32_MAX)) ? 1U : ms;
    /* 复核内核最近截止点：补偿“计算后、入睡前”新加入的更短超时 */
    latest = ros_idle_next_timeout();
    if (latest != UINT32_MAX && latest < sleep_ms) {
        sleep_ms = latest;
    }
    max_ms = 0x00FFFFFFUL / ticks_per_ms;   /* SysTick LOAD 为 24 位 */
    if (sleep_ms > max_ms) {
        sleep_ms = max_ms;
    }

    /* 先抵扣上次早唤醒累计的“不足 1 tick”余量，避免反复截断丢时间 */
    need = sleep_ms * ticks_per_ms;
    if (need > s_tickless_frac) {
        need -= s_tickless_frac;
    } else {
        need = 1U;                          /* 已到/越过边界：直接补 1 tick */
    }
    if (need <= 1U) {
        s_tickless_frac = 0U;
        ros_tick_increment(1U);
        return;
    }
    load = need - 1U;

    /* 关中断重配 SysTick；进入前清 pending，避免带着旧 SysTick 中断
     * 立即“伪唤醒”并按整段 sleep_ms 重复补偿 */
    __asm volatile ("cpsid i" ::: "memory");
    ROS_SCB_ICSR = (1UL << 26);             /* PENDSTCLR */
    ROS_SYSTICK_LOAD = load;
    ROS_SYSTICK_VAL = 0U;
    s_tickless_expired = 0U;
    s_tickless_active = 1U;
    __asm volatile ("cpsie i" ::: "memory");

    ROS_TRACE(ROS_EVT_TICKLESS_ENTER, sleep_ms, load);
    __asm volatile ("wfi" ::: "memory");

    /* 唤醒后立即恢复 1ms 周期；顺便清掉 SysTick pending，
     * 避免开中断后又执行一次 SysTick_Handler 多计 1 tick */
    __asm volatile ("cpsid i" ::: "memory");
    s_tickless_active = 0U;
    val = ROS_SYSTICK_VAL;
    ROS_SYSTICK_LOAD = ticks_per_ms - 1U;
    ROS_SYSTICK_VAL = 0U;
    ROS_SCB_ICSR = (1UL << 26);      /* PENDSTCLR */
    __asm volatile ("cpsie i" ::: "memory");

    if (s_tickless_expired) {
        progressed = need;
    } else if (val <= load) {
        progressed = load - val;        /* 被其它中断提前唤醒：已过周期数 */
    } else {
        progressed = 0U;
    }
    s_tickless_expired = 0U;

    /* 累计余量：满 1 tick 才推进，余数留到下次，避免累计漂移 */
    s_tickless_frac += progressed;
    elapsed = s_tickless_frac / ticks_per_ms;
    s_tickless_frac %= ticks_per_ms;

    ROS_TRACE(ROS_EVT_TICKLESS_EXIT, elapsed, val);

    if (elapsed > 0U) {
        ros_tick_increment(elapsed);
    }
}

