#ifndef ROS_TASK_H
#define ROS_TASK_H

/*
 * ros_task.h - 任务管理（ros_task.c）
 *
 * 静态分配：任务控制块与栈由调用者提供，内核不申请内存。
 * 任务状态、入口回调类型与 ros_task_t 的结构体定义都在本文件
 * （ros_task_t 的 typedef 前置声明在 ros_wait.h，见下方说明）。
 */

#include <stdint.h>
#include <stdbool.h>

#include "ros_config.h"   /* ROS_USE_* / 优先级常量 */
#include "ros_err.h"      /* 状态码 */
#include "list.h"         /* list_node_t */
#include "ros_wait.h"     /* ros_wait_queue_t / ros_task_t 前置声明 */
#include "ros_io.h"       /* stream_t */

#ifdef __cplusplus
extern "C" {
#endif

/* 任务名建议最大长度（仅约定，内核不强制截断） */
#define ROS_NAME_MAX 16

/*
 * 互斥量在 TCB 中只以指针形式出现。
 * ros_mutex_t 的 typedef 前置声明放在这里（完整定义见 ros_mutex.h），
 * 避免 ros_task.h 与 ros_mutex.h 循环包含。
 */
typedef struct ros_mutex ros_mutex_t;

/* ============================== 任务状态 ============================== */

typedef enum {
    ROS_TASK_READY = 0,    /* 就绪，等待调度 */
    ROS_TASK_RUNNING,      /* 正在运行 */
    ROS_TASK_BLOCKED,      /* 阻塞在信号量/互斥量/队列上 */
    ROS_TASK_DELAYED,      /* 睡眠中，等待 tick 到期 */
    ROS_TASK_TERMINATED,   /* 已退出，不再参与调度 */
    ROS_TASK_SUSPENDED     /* 被挂起，不参与调度（可恢复） */
} ros_task_state_e;

/* ============================== 回调类型 ============================== */

typedef void (*ros_entry_t)(void *arg);        /* 任务入口 */

/* ============================== 任务控制块 ============================== */

/* ros_task_t 的 typedef 见 ros_wait.h（其 API 需要任务句柄） */
struct ros_task {
    /* 移植层上下文：PC 端为 Fiber 句柄，STM32 端为保存的栈指针。
     * 必须是第一个成员：Cortex-M PendSV 汇编用 [tcb] 直接存取栈指针。 */
    void *stack_ptr;
    /* Cortex-M 异常返回码（EXC_RETURN）：记录该任务最近一次被异常打断时
     * 硬件压栈的帧类型（0xFFFFFFFD 基本帧 / 0xFFFFFFED FP 扩展帧）。
     * 任务切换必须按“目标任务的帧类型”返回，否则 FPU 任务与普通任务
     * 互切时硬件会从错误的偏移弹栈（PC/xPSR 取到浮点寄存器 → INVSTATE）。
     * 偏移固定为 4：移植层汇编用 [tcb,#4] 直接存取。 */
    uint32_t exc_return;
    void *stack_mem;                /* 任务栈内存（调用者提供） */
    uint32_t stack_size;            /* 任务栈大小（字节） */
    void *stack_alloc;              /* 动态栈的原始分配指针（栈底预留守护区后仍可 free） */

    const char *name;               /* 任务名（只读引用，不拷贝） */
    ros_entry_t entry;             /* 入口函数 */
    void *arg;                      /* 入口参数 */
    stream_t *stdio;               /* 任务标准输入输出（创建时继承创建者） */

    uint8_t priority;               /* 当前优先级：0 最高（含继承提升） */
    uint8_t base_priority;          /* 创建时的原始优先级，继承解除后恢复 */
    uint8_t suspend_count;          /* 嵌套挂起计数，减到 0 才恢复就绪 */
    ros_task_state_e state;        /* 当前状态 */

    list_node_t ready_node;         /* 就绪链表节点（每优先级一条环形链） */
    list_node_t delayed_node;       /* 延时链表节点（排序键 wake_tick） */
    list_node_t wait_node;          /* 阻塞等待对象链表节点（sort_key = 挂入时优先级） */
    list_node_t all_node;           /* 任务注册表节点（统计遍历用） */

    ros_wait_queue_t *wait_queue;   /* 当前所在的等待队列，NULL 表示未阻塞 */

    uint32_t wake_tick;             /* 延时/超时唤醒时刻 */
    void *wait_ptr;                 /* 队列等待者的数据缓冲指针 */

    int wait_result;                /* 被唤醒时写入的结果码 */

#if ROS_USE_TIME_SLICING
    uint32_t slice_remaining;       /* 本时间片剩余 tick */
#endif

#if ROS_USE_PRIORITY_INHERIT
    ros_mutex_t *wait_mutex;        /* 阻塞在哪个互斥量上（继承链传播用） */
    list_t held_mutexes;            /* 当前持有的互斥量表（优先级重算用） */
#endif

#if ROS_USE_EVENT
    uint32_t wait_bits;             /* 事件组等待的位掩码 */
    uint8_t wait_opt;               /* 事件组等待选项 */
#endif

#if ROS_USE_STATS
    uint32_t run_ticks;             /* 累计运行 tick 数 */
    uint32_t switches;              /* 被调度上 CPU 的次数 */
#endif

    uint32_t mem_used;              /* 当前持有的堆字节数（libc_* 记账） */
    uint32_t mem_peak;              /* 持有量峰值 */

#if ROS_USE_NOTIFY
    uint32_t notify_value;          /* 任务通知携带的值 */
    bool notify_pending;            /* 是否有未消费的通知 */
#endif

    bool created;                   /* 是否已创建（调试用） */
    bool stack_owned;               /* 栈是否由 ros_task_create_dynamic 分配 */
    bool zombie;                    /* 已退出、等待 idle 回收（动态任务） */
    list_node_t zombie_node;        /* 僵尸任务回收链节点 */
    uint16_t tid;                   /* 任务 ID：注册时分配，0 表示未注册 */
};

/*
 * 移植层契约：Cortex-M 的 PendSV / ros_port_start_first 汇编用
 * `ldr r0, [tcb]` 取 stack_ptr，因此它必须位于偏移 0。
 * 布局一旦变化，这里会直接编译失败，避免上板后难以定位的栈错乱。
 *
 * 仅对 32 位目标生效：64 位主机（ucontext 移植层）不使用该汇编契约，
 * 且指针 8 字节会让 exc_return 的偏移自然变为 8。
 */
#if UINTPTR_MAX == 0xFFFFFFFFu
typedef char ros_task_stack_ptr_must_be_first[
    (offsetof(ros_task_t, stack_ptr) == 0U) ? 1 : -1];

/* 移植层汇编用 [tcb,#4] 取 exc_return，偏移必须是 4 */
typedef char ros_task_exc_return_must_be_second[
    (offsetof(ros_task_t, exc_return) == 4U) ? 1 : -1];
#endif

/* ============================== API ============================== */

/*
 * 创建任务并加入就绪表。
 *   priority : 0..ROS_PRIORITY_IDLE-1（最低一级保留给空闲任务）
 *   stack_mem/stack_size : 调用者提供的栈内存与字节数
 * 返回 ROS_NO_MEMORY 表示移植层上下文构造失败。
 */
int ros_task_create(ros_task_t *task, const char *name,
                    uint8_t priority, ros_entry_t entry, void *arg,
                    void *stack_mem, uint32_t stack_size);

/*
 * 动态创建任务：TCB 与任务栈均由 libc_* 分配。
 * 返回任务句柄；参数非法或内存不足返回 NULL。
 * 说明：创建后任务处于就绪态；销毁必须调用 ros_task_destroy()，
 *       且不能在任务自己的上下文里销毁自己（应先 ros_task_exit()）。
 */
ros_task_t *ros_task_create_dynamic(const char *name, uint8_t priority,
                                    ros_entry_t entry, void *arg,
                                    uint32_t stack_size);

/*
 * 带 stdio 的创建接口：stdio 为 NULL 时继承创建者的 stdio。
 * 用于把任务的标准输入输出绑定到指定 UART / 虚拟串口 / 网络连接。
 */
int ros_task_create_io(ros_task_t *task, const char *name, uint8_t priority,
                       ros_entry_t entry, void *arg, void *stack_mem,
                       uint32_t stack_size, stream_t *stdio);

ros_task_t *ros_task_create_dynamic_io(const char *name, uint8_t priority,
                                       ros_entry_t entry, void *arg,
                                       uint32_t stack_size, stream_t *stdio);

/*
 * 查询 / 修改任务的 stdio（task 为 NULL 表示当前任务）。
 * stdio 传 NULL 表示恢复为默认 stdio；get 在任务未绑定时返回默认。
 */
stream_t *ros_task_get_stdio(const ros_task_t *task);
int ros_task_set_stdio(ros_task_t *task, stream_t *stdio);

/*
 * 销毁由 ros_task_create_dynamic() 创建的任务，释放栈、端口上下文与 TCB。
 * 仅允许销毁「就绪但未运行」或「已退出（TERMINATED）」的任务：
 *   - 当前正在运行的任务返回 ROS_BUSY（先 ros_task_exit()，由别的任务销毁）；
 *   - 阻塞/延时中的任务返回 ROS_BUSY（需先唤醒或让它退出）；
 *   - 静态创建的任务返回 ROS_INVALID_PARAM。
 */
int ros_task_destroy(ros_task_t *task);

/* 让出 CPU：当前任务回到同优先级队尾，触发一次调度 */
void ros_yield(void);

/* 终止当前任务并切走（通常不返回） */
void ros_task_exit(void);

/* 睡眠指定毫秒（基于 tick） */
void ros_sleep_ms(uint32_t ms);

/* 睡眠到指定 tick 时刻 */
void ros_sleep_until(uint32_t wake_tick);

/* 调整任务基准优先级（同时解除当前继承提升） */
int ros_task_set_priority(ros_task_t *task, uint8_t priority);

/*
 * 挂起任务：支持嵌套（计数），需同样次数的 resume 才恢复。
 * 仅允许挂起 READY / RUNNING / SUSPENDED 状态的任务；
 * BLOCKED / DELAYED / TERMINATED 返回 ROS_BUSY（与 destroy 一致的保守语义）。
 * 挂起当前任务时函数内部切走，被恢复后才返回。
 */
int ros_task_suspend(ros_task_t *task);

/* 恢复任务：嵌套计数减到 0 时重新进入就绪表 */
int ros_task_resume(ros_task_t *task);

/* 任务当前是否处于挂起态 */
bool ros_task_is_suspended(const ros_task_t *task);

/* 初始化任务注册表与通知队列（ros_init 调用） */
void ros_task_module_init(void);

/* 把任务 TCB 挂入任务注册表（ros_idle_init 使用） */
void ros_task_register(ros_task_t *task);

/*
 * 任务注册表遍历（供 ps / state 等诊断使用）：
 *   ros_task_first()      返回注册表中的首个任务，NULL 表示没有
 *   ros_task_next(task)   返回下一个任务，task 为 NULL 时从头开始
 *   ros_task_total()      当前注册任务数（含 idle，不含已退出任务）
 * 遍历期间不做临界区保护，只适用于诊断场景。
 */
ros_task_t *ros_task_first(void);
ros_task_t *ros_task_next(const ros_task_t *task);
uint32_t    ros_task_total(void);

/*
 * 按 tid / 名称查找注册表中的任务。
 *   ros_task_get(tid)     tid 为 0 或未注册返回 NULL
 *   ros_task_find(name)   name 为 NULL / 空串或未找到返回 NULL（大小写敏感）
 * 遍历期间不加锁，仅适用于诊断、记账等非实时场景。
 */
ros_task_t *ros_task_get(uint16_t tid);
ros_task_t *ros_task_find(const char *name);

/* 遍历任务注册表，清零每个任务的运行统计（ros_stats_reset 调用） */
void ros_task_reset_stats_all(void);

#if ROS_USE_NOTIFY

/* 初始化通知等待队列（由 ros_task_module_init 调用） */
void ros_notify_init(void);

/*
 * 向指定任务发送通知：若该任务正等待通知则立即唤醒。
 * 通知值保存到任务控制块，等待方取走后清除 pending。
 */
int ros_task_notify(ros_task_t *task, uint32_t value);

/*
 * 等待本任务的通知。
 *   timeout : ROS_TIMEOUT_FOREVER / ROS_TIMEOUT_NONE / 毫秒数
 *   value   : 可空，返回通知携带的值
 */
int ros_task_wait_notify(ros_task_t *task, uint32_t timeout, uint32_t *value);

/* 清除未消费的通知 */
void ros_task_notify_clear(ros_task_t *task);

#if ROS_USE_NOTIFY_MODES
/* 通知发送模式（与 FreeRTOS xTaskNotify 语义对齐） */
typedef enum {
    ROS_NOTIFY_OVERWRITE = 0,   /* 覆盖旧值（默认，等同 ros_task_notify） */
    ROS_NOTIFY_NO_OVERWRITE,    /* 已有未消费通知时不覆盖，返回 ROS_BUSY */
    ROS_NOTIFY_SET_BITS,        /* 与旧值按位或 */
    ROS_NOTIFY_INCREMENT        /* 旧值自增（忽略 value） */
} ros_notify_mode_e;

int ros_task_notify_ex(ros_task_t *task, uint32_t value, ros_notify_mode_e mode);
#endif

#endif /* ROS_USE_NOTIFY */

/* ============================== 生命周期扩展 ============================== */

/* 由 idle 任务调用：回收已退出动态任务的栈与 TCB（内核内部使用） */
void ros_task_reap(void);

/*
 * 强制终止任务（可作用于 READY/BLOCKED/DELAYED/SUSPENDED）：
 *   - 从等待队列/延时链表/就绪表摘除，标记 TERMINATED 并移出注册表；
 *   - 动态任务的栈与 TCB 交由 idle 回收；
 *   - 当前任务调用等价于 ros_task_exit()（不返回）；
 *   - 不释放该任务持有的互斥量（调用方需自行保证）。
 * 返回 ROS_OK / ROS_INVALID_PARAM。
 */
int ros_task_terminate(ros_task_t *task);

#ifdef __cplusplus
}
#endif

#endif /* ROS_TASK_H */
