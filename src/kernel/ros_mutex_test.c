/*
 * ros_mutex_test.c - 互斥量测试（对应 ros_mutex.c）
 *
 * 覆盖：基本加解锁、非递归、所有权校验、并发互斥、
 *       优先级继承与解锁后优先级回落。
 */

#include "test.h"
#include "ros.h"
#include "common.h"

#define MUTEX_ITERS 50

static ros_mutex_t s_mutex;
static ros_sem_t s_done;
static ros_task_t s_helper;
static ros_task_t s_counter_a;
static ros_task_t s_counter_b;
static uint8_t s_helper_stack[2048];
static uint8_t s_counter_stack_a[2048];
static uint8_t s_counter_stack_b[2048];

static volatile uint32_t s_counter;
static volatile int s_helper_result;

/* 辅助任务：在非持有者上下文尝试解锁，用于验证所有权校验
 * 说明：主任务先持锁再创建该任务，任务内 unlock 应返回 ROS_NOT_OWNER，
 *   结果写入 s_helper_result 供主任务断言。 */
static void helper_entry(void *arg)
{
    (void)arg;
    s_helper_result = ros_mutex_unlock(&s_mutex);
}

/* 并发计数任务：持锁保护共享计数，制造竞态窗口
 * 说明：每次在锁内读出、ros_yield 让出（模拟抢占窗口）、写回 +1；若互斥
 *   失效则会丢更新。结束时 give s_done 通知两个实例都已跑完。 */
static void counter_entry(void *arg)
{
    uint32_t i;
    uint32_t tmp;

    (void)arg;
    for (i = 0U; i < MUTEX_ITERS; i++) {
        (void)ros_mutex_lock(&s_mutex, 1000U);
        tmp = s_counter;
        ros_yield();               /* 临界区内让出，制造竞态窗口 */
        s_counter = tmp + 1U;
        (void)ros_mutex_unlock(&s_mutex);
    }
    (void)ros_sem_give(&s_done);
}

/* 用例：初始化校验、基本加解锁、非递归与所有权
 * 断言意图：NULL 初始化被拒；持有者可解锁且 owner 清空；非持有者（同任务
 *   非递归二次加锁）立即 ROS_BUSY；非持有者解锁返回 ROS_NOT_OWNER。
 * 若开启递归互斥，额外验证重复加锁需等次数解锁、owner 直到最后才清空。 */
static void test_mutex_basic(void)
{
    tf_begin("ros/互斥量-基本与所有权");

    TF_CHECK_INT(ros_mutex_init(NULL), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_mutex_init(&s_mutex), ROS_OK);

    TF_CHECK_INT(ros_mutex_lock(&s_mutex, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK(ros_current() == s_mutex.owner);

    /* 非递归：持有者再次加锁立即返回 ROS_BUSY（并未发生等待） */
    TF_CHECK_INT(ros_mutex_lock(&s_mutex, ROS_TIMEOUT_NONE), ROS_BUSY);

    TF_CHECK_INT(ros_mutex_unlock(&s_mutex), ROS_OK);
    TF_CHECK(s_mutex.owner == NULL);

    /* 非持有者解锁 */
    TF_CHECK_INT(ros_mutex_unlock(&s_mutex), ROS_NOT_OWNER);

#if ROS_USE_RECURSIVE_MUTEX
    /* 递归互斥量：同任务可重复加锁，需相同次数解锁 */
    TF_CHECK_INT(ros_mutex_init_recursive(&s_mutex), ROS_OK);
    TF_CHECK_INT(ros_mutex_lock(&s_mutex, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(ros_mutex_lock(&s_mutex, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK(ros_current() == s_mutex.owner);
    TF_CHECK_INT(ros_mutex_unlock(&s_mutex), ROS_OK);
    TF_CHECK(ros_current() == s_mutex.owner);
    TF_CHECK_INT(ros_mutex_unlock(&s_mutex), ROS_OK);
    TF_CHECK(s_mutex.owner == NULL);
#endif

    tf_end();
}

/* 用例：跨任务所有权校验
 * 断言意图：主任务持锁时由另一任务 unlock 应返回 ROS_NOT_OWNER，且不影响
 *   主任务后续正常解锁（证明所有权按任务判定，而非仅计数）。 */
static void test_mutex_other_owner(void)
{
    tf_begin("ros/互斥量-跨任务所有权");

    TF_CHECK_INT(ros_mutex_init(&s_mutex), ROS_OK);
    TF_CHECK_INT(ros_mutex_lock(&s_mutex, ROS_TIMEOUT_NONE), ROS_OK);

    s_helper_result = 12345;
    TF_CHECK_INT(ros_task_create(&s_helper, "mhelper", 3, helper_entry, NULL,
                                 s_helper_stack, sizeof(s_helper_stack)),
                 ROS_OK);

    ros_sleep_ms(1U);
    TF_CHECK_INT(s_helper_result, ROS_NOT_OWNER);
    TF_CHECK_INT(ros_mutex_unlock(&s_mutex), ROS_OK);

    tf_end();
}

/* 用例：两任务并发累加，验证互斥正确性
 * 断言意图：两个任务各累加 MUTEX_ITERS 次，临界区内让出制造竞态，最终计数
 *   必须精确等于 2*MUTEX_ITERS；否则说明临界区未互斥导致丢更新。 */
static void test_mutex_exclusion(void)
{
    tf_begin("ros/互斥量-并发互斥");

    s_counter = 0U;
    TF_CHECK_INT(ros_mutex_init(&s_mutex), ROS_OK);
    TF_CHECK_INT(ros_sem_init(&s_done, 0U), ROS_OK);

    TF_CHECK_INT(ros_task_create(&s_counter_a, "cnt-a", 3, counter_entry, NULL,
                                 s_counter_stack_a, sizeof(s_counter_stack_a)),
                 ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_counter_b, "cnt-b", 3, counter_entry, NULL,
                                 s_counter_stack_b, sizeof(s_counter_stack_b)),
                 ROS_OK);

    TF_CHECK_INT(ros_sem_take(&s_done, 2000U), ROS_OK);
    TF_CHECK_INT(ros_sem_take(&s_done, 2000U), ROS_OK);
    TF_CHECK_INT((int)s_counter, 2 * MUTEX_ITERS);

    tf_end();
}

/* ============================== 优先级继承 ============================== */

static ros_mutex_t s_inherit_mutex;
static ros_sem_t s_inherit_locked;
static ros_task_t s_low;
static ros_task_t s_high;
static uint8_t s_low_stack[4096];
static uint8_t s_high_stack[4096];

/* 低优先级任务：先持锁并通知主任务，睡眠期间被高优先级任务抢占
 * 说明：持锁 50ms 后解锁，并常驻循环以保持任务存活。 */
static void low_entry(void *arg)
{
    (void)arg;

    (void)ros_mutex_lock(&s_inherit_mutex, ROS_TIMEOUT_NONE);
    (void)ros_sem_give(&s_inherit_locked);

    ros_sleep_ms(50);
    (void)ros_mutex_unlock(&s_inherit_mutex);

    for (;;) {
        ros_sleep_ms(1000);
    }
}

/* 高优先级任务：稍后尝试加锁，触发优先级继承
 * 说明：延迟 10ms 后去抢被 low 持有的锁，应使 low 临时提升到本任务优先级。 */
static void high_entry(void *arg)
{
    (void)arg;

    ros_sleep_ms(10);
    (void)ros_mutex_lock(&s_inherit_mutex, ROS_TIMEOUT_NONE);

    for (;;) {
        ros_sleep_ms(1000);
    }
}

/* 用例：优先级继承与解锁后回落
 * 断言意图：low 持锁后 high 等待，low.priority 应提升到 high 的 2，而
 *   base_priority 保持 5；low 解锁后 owner 清空且 priority 回落到 5。 */
static void test_mutex_inherit(void)
{
    tf_begin("ros/互斥量-优先级继承");

    TF_CHECK_INT(ros_mutex_init(&s_inherit_mutex), ROS_OK);
    TF_CHECK_INT(ros_sem_init(&s_inherit_locked, 0U), ROS_OK);

    TF_CHECK_INT(ros_task_create(&s_low, "low", 5U, low_entry, NULL,
                                 s_low_stack, sizeof(s_low_stack)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_high, "high", 2U, high_entry, NULL,
                                 s_high_stack, sizeof(s_high_stack)), ROS_OK);

    TF_CHECK_INT(ros_sem_take(&s_inherit_locked, ROS_TIMEOUT_FOREVER), ROS_OK);
    ros_sleep_ms(20);

    TF_CHECK(s_inherit_mutex.owner == &s_low);
    TF_CHECK_INT(s_low.base_priority, 5);
    TF_CHECK_INT(s_low.priority, 2);      /* 被提升到等待者优先级 */

    ros_sleep_ms(100);

    TF_CHECK(s_inherit_mutex.owner == NULL);
    TF_CHECK_INT(s_low.priority, 5);      /* 解锁后回落 */

    tf_end();
}

/* ============================== 阻塞中提升优先级 ============================== */

static ros_sem_t s_prio_sem;
static ros_task_t s_prio_high;
static ros_task_t s_prio_low;
static uint8_t s_prio_high_stack[2048];
static uint8_t s_prio_low_stack[2048];
static volatile int s_prio_high_got;
static volatile int s_prio_low_got;

/* 等待链高优先级任务：在信号量上阻塞等待，成功后置标记
 * 说明：用于验证任务在阻塞等待期间被调整优先级后，唤醒顺序是否跟随新优先级。 */
static void prio_high_entry(void *arg)
{
    (void)arg;
    if (ros_sem_take(&s_prio_sem, 1000U) == ROS_OK) {
        s_prio_high_got = 1;
    }
}

/* 等待链低优先级任务：与高任务竞争同一信号量
 * 说明：成功后置标记；正常情况下应晚于被提升优先级的高任务被唤醒。 */
static void prio_low_entry(void *arg)
{
    (void)arg;
    if (ros_sem_take(&s_prio_sem, 1000U) == ROS_OK) {
        s_prio_low_got = 1;
    }
}

/* 用例：任务在等待链中阻塞时动态提升优先级
 * 断言意图：两任务都进入 sem 等待后把 high 调到更高（数值更小）优先级，首次
 *   give 应唤醒 high（s_prio_high_got=1 且 low 仍为 0），再次 give 才唤醒
 *   low；验证等待队列按调整后的优先级重排。 */
static void test_blocked_priority_change(void)
{
    tf_begin("ros/等待链-阻塞中提升优先级");

    s_prio_high_got = 0;
    s_prio_low_got = 0;
    TF_CHECK_INT(ros_sem_init(&s_prio_sem, 0U), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_prio_high, "p-high", 5U,
                                 prio_high_entry, NULL, s_prio_high_stack,
                                 sizeof(s_prio_high_stack)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_prio_low, "p-low", 4U,
                                 prio_low_entry, NULL, s_prio_low_stack,
                                 sizeof(s_prio_low_stack)), ROS_OK);

    ros_sleep_ms(3U);                   /* 两个任务都进入等待队列 */
    TF_CHECK_INT(ros_task_set_priority(&s_prio_high, 3U), ROS_OK);

    /* 提升后的高任务应从新优先级链被优先唤醒 */
    TF_CHECK_INT(ros_sem_give(&s_prio_sem), ROS_OK);
    ros_sleep_ms(2U);
    TF_CHECK_INT(s_prio_high_got, 1);
    TF_CHECK_INT(s_prio_low_got, 0);

    TF_CHECK_INT(ros_sem_give(&s_prio_sem), ROS_OK);
    ros_sleep_ms(2U);
    TF_CHECK_INT(s_prio_low_got, 1);

    tf_end();
}

/* 互斥量测试入口：依次运行各用例（测试框架按顺序在同任务内执行） */
void ros_test_mutex(void)
{
    test_mutex_basic();
    test_mutex_other_owner();
    test_mutex_exclusion();
    test_mutex_inherit();
    test_blocked_priority_change();
}
