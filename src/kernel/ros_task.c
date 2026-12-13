/*
 * ros_task.c - 任务管理：创建、让出、睡眠、退出、通知、注册表
 *
 * 任务生命周期：
 *   ros_task_create() 创建后进入就绪表并挂入任务注册表；
 *   被调度器选中时运行，直到 yield / sleep / 阻塞 / 退出；
 *   任务入口返回后由移植层调用 ros_task_exit() 标记终止并移出注册表。
 *
 * 栈溢出检测与水位线：
 *   创建时把整个任务栈按 32 位字填满 ROS_STACK_MAGIC，随后由移植层
 *   从栈顶写入初始帧。栈向下增长，因此从栈底向上数「连续保持魔数」
 *   的字数即为从未使用过的栈空间，ros_task_get_stats() 可直接读出水位。
 *   每次任务切换前额外校验栈底第一个字，作为越界的最后一道防线。
 */

#include "ros.h"
#include "common.h"
#include "ros_port.h"
#include "libc/mem.h"

#include <string.h>

/* 任务注册表：供 ros_stats_reset() 遍历所有任务清零运行统计 */
static list_t s_all_tasks;
/* 已退出、等待 idle 任务回收栈与 TCB 的动态任务（僵尸链） */
static list_t s_zombies;
/* 任务 ID 分配器：单调递增，永不复用（ps/kill 按 #tid 定位） */
static uint16_t s_next_tid;

#if ROS_USE_NOTIFY
/* 所有等待通知的任务共用一条 O(1) 等待队列 */
static ros_wait_queue_t s_notify_wait;
#endif

/* 初始化任务注册表与通知等待队列（由 ros_init 调用）。 */
void ros_task_module_init(void)
{
    list_init(&s_all_tasks);
    list_init(&s_zombies);
    s_next_tid = 0U;
#if ROS_USE_NOTIFY
    ros_notify_init();
#endif
}

/* 注册表挂链（调用者必须已持有临界区）。 */
static void ros_task_register_locked(ros_task_t *task)
{
    list_node_init(&task->all_node);
    task->tid = ++s_next_tid;
    if (task->tid == 0U) {
        task->tid = ++s_next_tid;       /* 回绕时跳过 0 */
    }
    list_add_tail(&s_all_tasks, &task->all_node);
}

/* 把任务 TCB 挂入全局注册表，供统计与遍历使用。 */
void ros_task_register(ros_task_t *task)
{
    if (task == NULL) {
        return;
    }

    ros_port_critical_enter();
    ros_task_register_locked(task);
    ros_port_critical_exit();
}

/* 返回注册表首个任务；空表或未初始化返回 NULL。 */
ros_task_t *ros_task_first(void)
{
    list_node_t *node;
    ros_task_t *task;

    ros_port_critical_enter();
    node = s_all_tasks.head.next;
    task = (node == NULL || node == &s_all_tasks.head)
               ? NULL
               : ROS_CONTAINER_OF(node, ros_task_t, all_node);
    ros_port_critical_exit();
    return task;
}

/* 返回 task 之后的注册表节点；task 为 NULL 时从表头开始。 */
ros_task_t *ros_task_next(const ros_task_t *task)
{
    list_node_t *node;
    ros_task_t *next;

    if (task == NULL) {
        return ros_task_first();
    }
    ros_port_critical_enter();
    node = task->all_node.next;
    next = (node == &s_all_tasks.head)
               ? NULL
               : ROS_CONTAINER_OF(node, ros_task_t, all_node);
    ros_port_critical_exit();
    return next;
}

/* 按 tid 查找任务；tid 为 0 或未注册返回 NULL。 */
ros_task_t *ros_task_get(uint16_t tid)
{
    ros_task_t *task;

    if (tid == 0U) {
        return NULL;
    }
    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        if (task->tid == tid) {
            return task;
        }
    }
    return NULL;
}

/* 按名称查找任务；name 为空或未找到返回 NULL（大小写敏感）。 */
ros_task_t *ros_task_find(const char *name)
{
    ros_task_t *task;

    if (name == NULL || name[0] == '\0') {
        return NULL;
    }
    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        if (task->name != NULL && strcmp(task->name, name) == 0) {
            return task;
        }
    }
    return NULL;
}

/* 当前注册任务总数（含 idle）。 */
uint32_t ros_task_total(void)
{
    uint32_t n = 0U;
    const ros_task_t *task;

    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        n++;
    }
    return n;
}

/* 遍历任务注册表，清零每个任务的运行统计。 */
void ros_task_reset_stats_all(void)
{
#if ROS_USE_STATS
    list_node_t *node;

    ros_port_critical_enter();
    for (node = s_all_tasks.head.next; node != &s_all_tasks.head;
         node = node->next) {
        ros_task_t *task = ROS_CONTAINER_OF(node, ros_task_t, all_node);

        task->run_ticks = 0U;
        task->switches = 0U;
    }
    ros_port_critical_exit();
#endif
}

#if ROS_USE_STACK_CHECK
/* 用魔数填满整个可对齐的任务栈 */
static void ros_stack_fill(void *stack_mem, uint32_t stack_size)
{
    uint32_t *words = (uint32_t *)stack_mem;
    uint32_t total = stack_size / (uint32_t)sizeof(uint32_t);
    uint32_t i;

    for (i = 0U; i < total; i++) {
        words[i] = ROS_STACK_MAGIC;
    }
}
#endif

#if ROS_USE_STACK_GUARD
/*
 * 栈底预留 MPU 守护区：把可用栈上移到按守护粒度对齐的位置，
 * 并使底部正好空出 ROS_STACK_GUARD_SIZE 字节供移植层设为不可访问。
 * 返回 true 时通过 out_mem / out_size 输出调整后的可用栈范围；
 * 返回 false（空间不足/无法对齐）时保持原栈，仅靠魔数校验。
 */
static bool ros_stack_reserve_guard(void *mem, uint32_t size,
                                    void **out_mem, uint32_t *out_size)
{
    uintptr_t base = (uintptr_t)mem;
    uintptr_t guard_end;
    uintptr_t top;
    uint32_t usable;

    guard_end = (base + (uintptr_t)(ROS_STACK_GUARD_SIZE - 1U)) &
                ~(uintptr_t)(ROS_STACK_GUARD_SIZE - 1U);
    guard_end += (uintptr_t)ROS_STACK_GUARD_SIZE;   /* 底部这段交给 MPU */
    top = base + (uintptr_t)size;
    if (guard_end >= top) {
        return false;
    }

    usable = (uint32_t)(top - guard_end) & ~7UL;    /* 8 字节栈对齐 */
    if (usable < ROS_STACK_MIN_SIZE) {
        return false;
    }

    *out_mem = (void *)guard_end;
    *out_size = usable;
    return true;
}
#endif

/*
 * 任务创建公共实现：校验参数、填充 TCB、填充栈魔数、构造移植层上下文，
 * 最后加入就绪表与任务注册表。stack_owned 标识栈是否由动态接口分配。
 */
static int ros_task_create_impl(ros_task_t *task, const char *name,
                                uint8_t priority, ros_entry_t entry,
                                void *arg, void *stack_mem,
                                uint32_t stack_size, bool stack_owned,
                                stream_t *stdio)
{
    bool preempt = false;
    void *stack_alloc = stack_owned ? stack_mem : NULL;
#if ROS_USE_STACK_GUARD
    bool guarded = false;
#endif
    int rc;

    if (task == NULL || entry == NULL || stack_mem == NULL || stack_size == 0U) {
        LOG_ERROR(ROS_TAG, "task_create: invalid param");
        return ROS_INVALID_PARAM;
    }
    if (priority >= ROS_PRIORITY_IDLE) {
        LOG_ERROR(ROS_TAG, "task_create: priority %u reserved for idle", (unsigned)priority);
        return ROS_INVALID_PARAM;   /* 最低优先级保留给空闲任务 */
    }

#if ROS_USE_STACK_GUARD
    /* 栈底预留守护区：调整后的范围用于上下文/水位线/守护，原始指针留给 free */
    if (ros_stack_reserve_guard(stack_mem, stack_size, &stack_mem, &stack_size)) {
        guarded = true;
    }
#endif

    /* 清空并填充控制块 */
    memset(task, 0, sizeof(*task));
    task->name = name;
    task->priority = priority;
    task->base_priority = priority;
    task->entry = entry;
    task->arg = arg;
    task->stack_mem = stack_mem;
    task->stack_size = stack_size;
    task->stack_alloc = stack_alloc;
    /* stdio 未指定时继承创建者（脚本 JOB 因此共享父任务的 stdio） */
    task->stdio = (stdio != NULL) ? stdio : ros_stdio();
    task->state = ROS_TASK_READY;
    task->created = true;
    task->stack_owned = stack_owned;

#if ROS_USE_TIME_SLICING
    task->slice_remaining = ROS_TIME_SLICE_TICKS;
#endif
#if ROS_USE_PRIORITY_INHERIT
    task->wait_mutex = NULL;
    list_init(&task->held_mutexes);
#endif

#if ROS_USE_STACK_CHECK
    /* 必须在构造上下文之前填充：初始帧会覆盖栈顶部分魔数 */
    ros_stack_fill(stack_mem, stack_size);
#endif

    /* 链表节点初始化为游离态 */
    list_node_init(&task->ready_node);
    list_node_init(&task->delayed_node);
    list_node_init(&task->wait_node);
    list_node_init(&task->zombie_node);
    task->zombie = false;
    task->wait_queue = NULL;

#if ROS_USE_STACK_GUARD
    /* 栈底交给 MPU：平台无 MPU 或 region 用尽时返回非 0，仍由魔数校验兜底 */
    if (guarded) {
        (void)ros_port_stack_guard(stack_mem);
    }
#endif

    /* 由移植层构造任务上下文/栈帧；失败时不得进入就绪表 */
    rc = ros_port_stack_init(task);
    if (rc != ROS_OK) {
        LOG_ERROR(ROS_TAG, "task_create: port stack init failed: %d", rc);
#if ROS_USE_STACK_GUARD
        /* 栈会被调用方释放：先撤销守护，避免 region 指向已回收内存 */
        if (guarded) {
            ros_port_stack_unguard(stack_mem);
        }
#endif
        return rc;
    }

    /* 加入就绪表与任务注册表：必须在同一临界区完成，
     * 否则新任务可能在 tid 尚未分配时就运行，内存记账落到 tid==0。 */
    ros_port_critical_enter();
    ROS_TRACE(ROS_EVT_TASK_CREATE, (uint32_t)(uintptr_t)task, priority);
    ros_trace_name(task, ROS_TRACE_NAME_TASK, name);

    ros_task_register_locked(task);
    ros_make_ready(task);
    /* 新任务优先级高于当前任务：退出临界区后立即抢占 */
    if (ros_current_task != NULL &&
        task->priority < ros_current_task->priority) {
        preempt = true;
    }
    ros_port_critical_exit();

    if (preempt) {
        ros_sched();
    }

    LOG_INFO(ROS_TAG, "task create: name=%s prio=%u stack=%u tcb=%08x mem=%08x",
              name != NULL ? name : "?", (unsigned)priority,
              (unsigned)stack_size, (unsigned)(uintptr_t)task,
              (unsigned)(uintptr_t)stack_mem);
    return ROS_OK;
}

/* 静态创建任务：TCB 与任务栈均由调用者提供。 */
int ros_task_create(ros_task_t *task, const char *name,
                    uint8_t priority, ros_entry_t entry, void *arg,
                    void *stack_mem, uint32_t stack_size)
{
    return ros_task_create_impl(task, name, priority, entry, arg,
                                stack_mem, stack_size, false, NULL);
}

/* 静态创建任务：并显式指定 stdio。 */
int ros_task_create_io(ros_task_t *task, const char *name,
                       uint8_t priority, ros_entry_t entry, void *arg,
                       void *stack_mem, uint32_t stack_size, stream_t *stdio)
{
    return ros_task_create_impl(task, name, priority, entry, arg,
                                stack_mem, stack_size, false, stdio);
}

/* 动态创建的公共实现：stdio 为 NULL 时继承创建者。 */
static ros_task_t *ros_task_create_dynamic_impl(const char *name,
                                                uint8_t priority,
                                                ros_entry_t entry, void *arg,
                                                uint32_t stack_size,
                                                stream_t *stdio)
{
    ros_task_t *task;
    void *stack;

    if (entry == NULL || stack_size == 0U) {
        LOG_ERROR(ROS_TAG, "task_create_dynamic: invalid param");
        return NULL;
    }

    /* 先回收僵尸任务，避免“退出后立即重建”时堆被旧栈暂时占满 */
    ros_task_reap();

    task = (ros_task_t *)calloc(1U, sizeof(*task));
    if (task == NULL) {
        LOG_ERROR(ROS_TAG, "task_create_dynamic: no memory for tcb");
        return NULL;
    }
    stack = malloc(stack_size);
    if (stack == NULL) {
        LOG_ERROR(ROS_TAG, "task_create_dynamic: no memory for stack");
        free(task);
        return NULL;
    }

    if (ros_task_create_impl(task, name, priority, entry, arg,
                             stack, stack_size, true, stdio) != ROS_OK) {
        free(stack);
        free(task);
        return NULL;
    }

    return task;
}

/* 动态创建任务：TCB 与任务栈均由 libc_* 分配，失败返回 NULL。 */
ros_task_t *ros_task_create_dynamic(const char *name, uint8_t priority,
                                    ros_entry_t entry, void *arg,
                                    uint32_t stack_size)
{
    return ros_task_create_dynamic_impl(name, priority, entry, arg,
                                        stack_size, NULL);
}

/* 动态创建任务：并显式指定 stdio。 */
ros_task_t *ros_task_create_dynamic_io(const char *name, uint8_t priority,
                                       ros_entry_t entry, void *arg,
                                       uint32_t stack_size, stream_t *stdio)
{
    return ros_task_create_dynamic_impl(name, priority, entry, arg,
                                        stack_size, stdio);
}

stream_t *ros_task_get_stdio(const ros_task_t *task)
{
    if (task == NULL) {
        task = ros_current_task;
    }
    if (task != NULL && task->stdio != NULL) {
        return task->stdio;
    }
    return ros_io_default();
}

int ros_task_set_stdio(ros_task_t *task, stream_t *stdio)
{
    if (task == NULL) {
        task = ros_current_task;
    }
    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }
    task->stdio = (stdio != NULL) ? stdio : ros_io_default();
    return ROS_OK;
}

/*
 * 销毁动态任务：仅允许销毁「就绪未运行」或「已退出」的任务；
 * 运行/阻塞/延时中的任务返回 ROS_BUSY（需先退出由其他任务回收）。
 * 成功时依次释放端口上下文、任务栈与 TCB。
 */
int ros_task_destroy(ros_task_t *task)
{
    bool was_ready = false;
    bool zombie_claimed = false;

    if (task == NULL || task == ros_idle_task || !task->stack_owned) {
        return ROS_INVALID_PARAM;   /* 仅支持动态创建的任务 */
    }
    if (task == ros_current_task) {
        return ROS_BUSY;            /* 不能在自身上下文释放自己的栈 */
    }

    /* 已退出任务可能已在僵尸链上：先原子摘除，避免与 idle 回收重复释放 */
    ros_port_critical_enter();
    if (task->zombie) {
        list_remove(&task->zombie_node);
        task->zombie = false;
        zombie_claimed = true;
    }
    ros_port_critical_exit();

    if (!zombie_claimed) {
        if (task->state == ROS_TASK_TERMINATED) {
            return ROS_BUSY;        /* 已被 idle 回收或不是本内核管理的退出任务 */
        }
        if (ros_sched_remove(task, &was_ready) != ROS_OK) {
            return ROS_BUSY;        /* 运行/阻塞/延时中的任务不能销毁 */
        }
        if (was_ready) {
            ros_port_critical_enter();
            list_remove(&task->all_node);
            ros_port_critical_exit();
        }
    }

    LOG_INFO(ROS_TAG, "task destroy: name=%s",
              task->name != NULL ? task->name : "?");

    ROS_TRACE(ROS_EVT_TASK_DESTROY, (uint32_t)(uintptr_t)task, 0U);

    ros_port_stack_deinit(task);
    free(task->stack_alloc);
    free(task);
    return ROS_OK;
}

/*
 * 回收僵尸任务（由 idle 任务调用）：
 * 已退出动态任务的栈与 TCB 在切换到 idle 之后才能安全释放。
 */
void ros_task_reap(void)
{
    for (;;) {
        list_node_t *node;
        ros_task_t *task;

        ros_port_critical_enter();
        node = list_pop_first(&s_zombies);
        if (node != NULL) {
            task = ROS_CONTAINER_OF(node, ros_task_t, zombie_node);
            task->zombie = false;
        }
        ros_port_critical_exit();

        if (node == NULL) {
            break;
        }
        ros_port_stack_deinit(task);
        free(task->stack_alloc);
        free(task);
    }
}

/*
 * 强制终止任务：从等待/延时/就绪链摘除并移出注册表。
 * 动态任务的资源进入僵尸链由 idle 回收；当前任务等价于 ros_task_exit()。
 * 注意：不会释放该任务占有的互斥量。
 */
int ros_task_terminate(ros_task_t *task)
{
    if (task == NULL || task == ros_idle_task) {
        return ROS_INVALID_PARAM;
    }
    if (task == ros_current_task) {
        ros_task_exit();            /* 不返回 */
        return ROS_OK;
    }

    ros_port_critical_enter();
    if (task->state == ROS_TASK_TERMINATED) {
        ros_port_critical_exit();
        return ROS_OK;              /* 已退出：幂等 */
    }

    /* 从等待队列与延时链摘除（可能同时位于两者） */
    if (task->wait_queue != NULL) {
        ros_wait_queue_remove(task->wait_queue, task);
    }
    list_remove(&task->delayed_node);

    if (task->state == ROS_TASK_READY) {
        bool was_ready = false;

        (void)ros_sched_remove(task, &was_ready);   /* 置 TERMINATED 并摘就绪链 */
    } else {
        task->state = ROS_TASK_TERMINATED;
    }

    list_remove(&task->all_node);
    if (task->stack_owned) {
        task->zombie = true;
        list_add_tail(&s_zombies, &task->zombie_node);
    }
    ros_port_critical_exit();

    LOG_WARN(ROS_TAG, "task terminate: %s",
                  task->name != NULL ? task->name : "?");
    return ROS_OK;
}

/* 让出 CPU：当前任务放回同优先级就绪队尾，触发一次调度。 */
void ros_yield(void)
{
    ros_task_t *cur = ros_current_task;
    ros_task_t *next;

    if (ros_in_isr()) {
        /* 中断上下文不能就地切换栈：请求 PendSV 在异常退出时完成调度 */
        LOG_WARN(ROS_TAG, "yield: forbidden in ISR, request PendSV instead");
        ros_port_request_switch();
        return;
    }

    ros_port_critical_enter();
    if (cur != NULL && cur != ros_idle_task &&
        cur->state != ROS_TASK_TERMINATED) {
        /* 放回同优先级就绪表尾，实现同优先级轮转 */
        ros_make_ready(cur);
    }
    next = ros_sched_pick();
    ros_port_critical_exit();

    ros_sched_switch(next);
}

/* 终止当前任务：标记 TERMINATED、移出注册表并切换到下一个任务（通常不返回）。 */
void ros_task_exit(void)
{
    ros_task_t *cur = ros_current_task;
    ros_task_t *next;

    if (ros_in_isr()) {
        LOG_ERROR(ROS_TAG, "task_exit: forbidden in ISR");
        return;
    }

    if (cur != NULL && cur == ros_idle_task) {
        /*
         * 空闲任务是调度器的兜底任务，绝不允许退出。
         * 走到这里说明 idle 栈/上下文已被破坏，直接停机并保留现场。
         */
        LOG_ERROR(ROS_TAG, "idle task must not exit (stack overflow?)");
        for (;;) {
            ros_port_idle();
        }
    }

    ros_port_critical_enter();
    if (cur != NULL) {
        cur->state = ROS_TASK_TERMINATED;
        list_remove(&cur->all_node);
        if (cur->stack_owned) {
            /* 动态任务的栈/TCB 不能由自身释放：挂入僵尸链，由 idle 回收 */
            cur->zombie = true;
            list_add_tail(&s_zombies, &cur->zombie_node);
        }
    }
    next = ros_sched_pick();
    ros_port_critical_exit();

    LOG_INFO(ROS_TAG, "task exit: %s",
              (cur != NULL && cur->name != NULL) ? cur->name : "?");

    ROS_TRACE(ROS_EVT_TASK_EXIT, (uint32_t)(uintptr_t)cur, 0U);

    ros_sched_switch(next);    /* 切走，通常不再返回 */

    for (;;) {
        ros_yield();   /* 兜底：万一被重新调度也立即让出 */
    }
}

/* 睡眠指定毫秒（基于系统 tick）。 */
void ros_sleep_ms(uint32_t ms)
{
    ros_sleep_until(ros_tick_get() + ms);
}

/*
 * 睡眠到指定 tick 时刻：挂入延时链表并切换任务，
 * 到期后由 ros_tick_increment() 唤醒。
 */
void ros_sleep_until(uint32_t wake_tick)
{
    ros_task_t *cur = ros_current_task;
    ros_task_t *next;

    if (ros_in_isr()) {
        LOG_WARN(ROS_TAG, "sleep: forbidden in ISR");
        return;
    }
    if (cur == NULL || cur == ros_idle_task) {
        return;         /* 空闲任务/未启动时不睡眠 */
    }
    if (!ROS_TICK_AFTER(wake_tick, ros_tick_count)) {
        return;         /* 已到期，无需睡眠 */
    }

    ros_port_critical_enter();
    cur->wake_tick = wake_tick;
    cur->state = ROS_TASK_DELAYED;
    ros_delayed_add(cur);
    next = ros_sched_pick();   /* 入表与选择在同一临界区，避免唤醒竞态 */
    ros_port_critical_exit();

    LOG_DEBUG(ROS_TAG, "sleep: task=%s until=%u",
              cur->name != NULL ? cur->name : "?", (unsigned)wake_tick);

    ROS_TRACE(ROS_EVT_TASK_SLEEP, (uint32_t)(uintptr_t)cur,
              wake_tick - ros_tick_count);

    ros_sched_switch(next);    /* 切走，tick 到期后由 ros_tick.c 唤醒 */
}

/*
 * 修改任务基准优先级：处于继承提升状态时只更新基准值，
 * 待继承解除后自然回落，避免破坏优先级继承链。
 */
int ros_task_set_priority(ros_task_t *task, uint8_t priority)
{
    bool preempt = false;
    uint8_t old_base;

    if (task == NULL || priority >= ROS_PRIORITY_IDLE) {
        return ROS_INVALID_PARAM;
    }

    ros_port_critical_enter();
    old_base = task->base_priority;
    task->base_priority = priority;

    /* 仅在未处于继承提升状态时立即生效，否则等继承解除后自然回落 */
    if (task->priority == old_base) {
        ros_sched_change_priority_locked(task, priority);
        if (ros_current_task != NULL && task->state == ROS_TASK_READY &&
            task->priority < ros_current_task->priority) {
            preempt = true;             /* 提升了就绪任务：立即抢占 */
        }
    }
    ros_port_critical_exit();

    if (preempt) {
        ros_sched();
    }
    return ROS_OK;
}

/* ============================== 挂起 / 恢复 ============================== */

int ros_task_suspend(ros_task_t *task)
{
    ros_task_t *cur = ros_current_task;
    ros_task_t *next = NULL;
    int rc;

    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }
    if (ros_in_isr()) {
        LOG_ERROR(ROS_TAG, "task_suspend: forbidden in ISR");
        return ROS_FORBIDDEN_IN_ISR;
    }

    /* 状态迁移、嵌套计数与「挂起自己后选下一个任务」在同一临界区完成：
     * 否则中间窗口内 resume 会把已挂起的任务重新放回就绪表。 */
    ros_port_critical_enter();
    if (task->suspend_count == 0xFFU) {
        ros_port_critical_exit();
        return ROS_ERROR;
    }
    rc = ros_sched_suspend_locked(task);
    if (rc == ROS_OK) {
        task->suspend_count++;
        if (task == cur) {
            next = ros_sched_pick();
        }
    }
    ros_port_critical_exit();
    if (rc != ROS_OK) {
        return rc;
    }

    ROS_TRACE(ROS_EVT_TASK_SUSPEND, (uint32_t)(uintptr_t)task,
              task->suspend_count);

    /* 挂起自己：当前任务已不在就绪表，直接切走 */
    if (task == cur) {
        ros_sched_switch(next);
    }

    return ROS_OK;
}

int ros_task_resume(ros_task_t *task)
{
    bool resume_now = false;
    bool preempt = false;

    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }

    /* 计数递减、状态迁回就绪表在同一临界区完成，避免嵌套挂起被少减一次 */
    ros_port_critical_enter();
    if ((task->suspend_count == 0U) ||
        (task->state != ROS_TASK_SUSPENDED)) {
        ros_port_critical_exit();
        return ROS_NOT_READY;
    }
    task->suspend_count--;
    if (task->suspend_count == 0U) {
        (void)ros_sched_resume_locked(task);
        resume_now = true;
        preempt = ros_sched_preempt_needed();
    }
    ros_port_critical_exit();

    if (!resume_now) {
        return ROS_OK;               /* 仍有嵌套挂起，保持挂起态 */
    }

    ROS_TRACE(ROS_EVT_TASK_RESUME, (uint32_t)(uintptr_t)task, 0U);

    /* 恢复了更高优先级任务：ISR 中请求 PendSV，任务上下文主动让出 */
    if (preempt) {
        if (ros_in_isr()) {
            ros_port_request_switch();
        } else {
            ros_yield();
        }
    }

    return ROS_OK;
}

bool ros_task_is_suspended(const ros_task_t *task)
{
    return (task != NULL) && (task->state == ROS_TASK_SUSPENDED);
}

/* ============================== 任务通知 ============================== */

#if ROS_USE_NOTIFY

/* 初始化通知等待队列（所有等待通知的任务共用）。 */
void ros_notify_init(void)
{
    ros_wait_queue_init(&s_notify_wait);
}

#if ROS_USE_NOTIFY_MODES
/*
 * 按模式发送通知：
 *   OVERWRITE    覆盖旧值（默认）
 *   NO_OVERWRITE 已有未消费通知时返回 ROS_BUSY，不覆盖
 *   SET_BITS     与旧值按位或
 *   INCREMENT    旧值自增（忽略 value）
 */
int ros_task_notify_ex(ros_task_t *task, uint32_t value, ros_notify_mode_e mode)
{
    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }

    ros_port_critical_enter();
    switch (mode) {
    case ROS_NOTIFY_NO_OVERWRITE:
        if (task->notify_pending) {
            ros_port_critical_exit();
            return ROS_BUSY;
        }
        task->notify_value = value;
        break;
    case ROS_NOTIFY_SET_BITS:
        task->notify_value |= value;
        break;
    case ROS_NOTIFY_INCREMENT:
        task->notify_value++;
        break;
    case ROS_NOTIFY_OVERWRITE:
    default:
        task->notify_value = value;
        break;
    }
    task->notify_pending = true;

    /* O(1) 判断该任务是否正阻塞在通知队列上 */
    if (ros_wait_queue_contains(&s_notify_wait, task)) {
        ros_task_wake(task, ROS_OK);
    }
    ros_port_critical_exit();

    ROS_TRACE_OBJ(ROS_EVT_NOTIFY, (uint32_t)(uintptr_t)task, value);
    return ROS_OK;
}
#endif

/*
 * 向指定任务发送通知：保存通知值并置 pending；
 * 若该任务正阻塞在通知队列上则立即唤醒。
 */
int ros_task_notify(ros_task_t *task, uint32_t value)
{
#if ROS_USE_NOTIFY_MODES
    return ros_task_notify_ex(task, value, ROS_NOTIFY_OVERWRITE);
#else
    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }

    ros_port_critical_enter();
    task->notify_value = value;
    task->notify_pending = true;

    if (ros_wait_queue_contains(&s_notify_wait, task)) {
        ros_task_wake(task, ROS_OK);
    }
    ros_port_critical_exit();

    ROS_TRACE_OBJ(ROS_EVT_NOTIFY, (uint32_t)(uintptr_t)task, value);
    return ROS_OK;
#endif
}

/*
 * 等待本任务通知：已有 pending 立即取走；
 * 否则按 timeout 阻塞在通知队列上，唤醒后返回通知值。
 */
int ros_task_wait_notify(ros_task_t *task, uint32_t timeout, uint32_t *value)
{
    int rc;
    uint32_t deadline;

    if (task == NULL) {
        return ROS_INVALID_PARAM;
    }
    if (!ros_wait_blockable(timeout)) {
        return ROS_FORBIDDEN_IN_ISR;
    }

    deadline = ros_tick_get() + timeout;

    for (;;) {
        ros_port_critical_enter();
        if (task->notify_pending) {
            task->notify_pending = false;
            if (value != NULL) {
                *value = task->notify_value;
            }
            ros_port_critical_exit();
            return ROS_OK;
        }

        /* 判空与入链同临界区：否则窗口内 notify 会找不到等待者而丢失 */
        rc = ros_wait_retry_locked(&s_notify_wait, deadline, timeout);
        if (rc != ROS_OK) {
            return rc;                  /* 等待原语返回时已退出临界区 */
        }
    }
}

/* 清除未消费的通知（丢弃通知值）。 */
void ros_task_notify_clear(ros_task_t *task)
{
    if (task == NULL) {
        return;
    }

    ros_port_critical_enter();
    task->notify_pending = false;
    ros_port_critical_exit();
}

#endif /* ROS_USE_NOTIFY */
