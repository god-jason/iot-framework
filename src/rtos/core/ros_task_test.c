/*
 * ros_task_test.c - 任务测试（对应 ros_task.c）
 *
 * 覆盖：创建参数校验、tick 与睡眠、同优先级轮转、优先级调度、
 *       任务退出、并行输出、任务通知、优先级动态调整。
 */

#include "test.h"
#include "ros.h"
#include "common.h"

/* ============================== 静态对象 ============================== */

static ros_task_t s_dummy;
static ros_task_t s_worker_a;
static ros_task_t s_worker_b;
static ros_task_t s_worker_high;
static ros_task_t s_worker_low;
static ros_task_t s_exit_task;
static ros_task_t s_prio_task;
static ros_task_t s_par1;
static ros_task_t s_par2;
static ros_task_t s_par3;

static uint8_t s_dummy_stack[2048];
static uint8_t s_worker_stack_a[2048];
static uint8_t s_worker_stack_b[2048];
static uint8_t s_worker_stack_h[2048];
static uint8_t s_worker_stack_l[2048];
static uint8_t s_exit_stack[2048];
static uint8_t s_prio_stack[2048];
static uint8_t s_par_stack1[3072];
static uint8_t s_par_stack2[3072];
static uint8_t s_par_stack3[3072];

static char s_order[16];
static int s_order_len;

static char s_parallel_log[16];
static int s_parallel_len;

static volatile int s_exit_ran;

/* ============================== 辅助任务 ============================== */

/* 记录执行顺序字符到 s_order
 * 说明：带边界检查避免溢出，供轮转/优先级用例断言任务实际的调度顺序。 */
static void record(char c)
{
    if (s_order_len < (int)sizeof(s_order) - 1) {
        s_order[s_order_len++] = c;
    }
}

/* 占位任务：仅长睡眠，用于创建参数校验等不关心行为的用例 */
static void dummy_entry(void *arg)
{
    (void)arg;
    ros_sleep_ms(100000);
}

/* 轮转任务 A：先记录 'A' 再长睡眠，验证同优先级先后顺序 */
static void worker_a_entry(void *arg)
{
    (void)arg;
    record('A');
    ros_sleep_ms(100000);
}

/* 轮转任务 B：先记录 'B' 再长睡眠，验证同优先级先后顺序 */
static void worker_b_entry(void *arg)
{
    (void)arg;
    record('B');
    ros_sleep_ms(100000);
}

/* 高优先级任务：记录 'H'，用于验证优先级高的先运行 */
static void worker_high_entry(void *arg)
{
    (void)arg;
    record('H');
    ros_sleep_ms(100000);
}

/* 低优先级任务：记录 'L'，用于验证优先级低的后运行 */
static void worker_low_entry(void *arg)
{
    (void)arg;
    record('L');
    ros_sleep_ms(100000);
}

/* 退出任务：置位 s_exit_ran 后直接返回，任务应转为 TERMINATED */
static void exit_entry(void *arg)
{
    (void)arg;
    s_exit_ran = 1;
}

/* 常驻任务：循环长睡眠，供动态调整优先级用例使用 */
static void prio_entry(void *arg)
{
    (void)arg;
    for (;;) {
        ros_sleep_ms(1000);
    }
}

/* 并行输出任务：按 arg 给出的 id 记录 3 轮并 yield
 * 说明：3 个同优先级任务交替，期望日志呈 "123" 重复 3 次，验证时间片轮转。 */
static void parallel_entry(void *arg)
{
    int id = (int)(intptr_t)arg;
    int round;

    for (round = 1; round <= 3; round++) {
        if (s_parallel_len < (int)sizeof(s_parallel_log) - 1) {
            s_parallel_log[s_parallel_len++] = (char)('0' + id);
        }
        ros_yield();
    }
}

/* ============================== 用例 ============================== */

/* 用例：任务创建参数校验与字段初始化
 * 断言意图：NULL 任务/入口/栈、栈大小 0、IDLE 优先级均被拒；合法创建后
 *   created 置位、priority 等于传入值。 */
static void test_task_create(void)
{
    tf_begin("ros/任务创建参数校验");

    TF_CHECK(ros_current() != NULL);
    /* 测试运行在宿主应用任务中（ros-test 为 app），名称只校验非空 */
    TF_CHECK(ros_current()->name != NULL && ros_current()->name[0] != '\0');

    TF_CHECK_INT(ros_task_create(NULL, "x", 1, dummy_entry, NULL,
                                 s_dummy_stack, sizeof(s_dummy_stack)),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_create(&s_dummy, "x", 1, NULL, NULL,
                                 s_dummy_stack, sizeof(s_dummy_stack)),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_create(&s_dummy, "x", 1, dummy_entry, NULL,
                                 NULL, sizeof(s_dummy_stack)),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_create(&s_dummy, "x", 1, dummy_entry, NULL,
                                 s_dummy_stack, 0U),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_create(&s_dummy, "x", ROS_PRIORITY_IDLE,
                                 dummy_entry, NULL,
                                 s_dummy_stack, sizeof(s_dummy_stack)),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_create(&s_dummy, "dummy", 5, dummy_entry, NULL,
                                 s_dummy_stack, sizeof(s_dummy_stack)),
                 ROS_OK);
    TF_CHECK(s_dummy.created);
    TF_CHECK_INT(s_dummy.priority, 5);

    tf_end();
}

/* 用例：tick 计数与睡眠
 * 断言意图：tick_increment/ros_tick 使计数按预期增长；sleep_ms/sleep_until
 *   至少等到目标时刻；已到期的 sleep_until 不应再睡眠（差值 0）。 */
static void test_tick_sleep(void)
{
    uint32_t t0;

    tf_begin("ros/tick 与睡眠");

    t0 = ros_tick_get();
    ros_tick_increment(10U);
    TF_CHECK_INT((int)(ros_tick_get() - t0), 10);

    ros_tick();
    TF_CHECK_INT((int)(ros_tick_get() - t0), 11);

    t0 = ros_tick_get();
    ros_sleep_ms(5U);
    TF_CHECK((ros_tick_get() - t0) >= 5U);

    t0 = ros_tick_get();
    ros_sleep_until(t0 + 3U);
    TF_CHECK((ros_tick_get() - t0) >= 3U);

    /* 已到期时刻不应睡眠 */
    t0 = ros_tick_get();
    ros_sleep_until(t0);
    TF_CHECK_INT((int)(ros_tick_get() - t0), 0);

    tf_end();
}

/* 用例：同优先级时间片轮转
 * 断言意图：两个同优先级任务各记录一次后睡眠，顺序应为 "AB"（先创建先运行
 *   且能轮转），证明轮转调度生效。 */
static void test_round_robin(void)
{
    tf_begin("ros/同优先级轮转");

    s_order_len = 0;
    TF_CHECK_INT(ros_task_create(&s_worker_a, "a", 5, worker_a_entry, NULL,
                                 s_worker_stack_a, sizeof(s_worker_stack_a)),
                 ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_worker_b, "b", 5, worker_b_entry, NULL,
                                 s_worker_stack_b, sizeof(s_worker_stack_b)),
                 ROS_OK);

    ros_sleep_ms(1U);
    s_order[s_order_len] = '\0';
    TF_CHECK_STR(s_order, "AB");

    tf_end();
}

/* 用例：不同优先级调度
 * 断言意图：高优先级任务先于低优先级任务运行，记录顺序为 "HL"。 */
static void test_priority(void)
{
    tf_begin("ros/优先级调度");

    s_order_len = 0;
    TF_CHECK_INT(ros_task_create(&s_worker_high, "high", 1,
                                 worker_high_entry, NULL,
                                 s_worker_stack_h, sizeof(s_worker_stack_h)),
                 ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_worker_low, "low", 5,
                                 worker_low_entry, NULL,
                                 s_worker_stack_l, sizeof(s_worker_stack_l)),
                 ROS_OK);

    ros_sleep_ms(1U);
    s_order[s_order_len] = '\0';
    TF_CHECK_STR(s_order, "HL");

    tf_end();
}

/* 用例：任务自然退出
 * 断言意图：入口返回后任务应已执行（s_exit_ran=1）且状态变为
 *   ROS_TASK_TERMINATED。 */
static void test_task_exit(void)
{
    tf_begin("ros/任务退出");

    s_exit_ran = 0;
    TF_CHECK_INT(ros_task_create(&s_exit_task, "exit", 5, exit_entry, NULL,
                                 s_exit_stack, sizeof(s_exit_stack)),
                 ROS_OK);
    ros_sleep_ms(1U);
    TF_CHECK_INT(s_exit_ran, 1);
    TF_CHECK_INT(s_exit_task.state, ROS_TASK_TERMINATED);

    tf_end();
}

/* 用例：多任务并行输出与轮转
 * 断言意图：3 个同优先级任务各跑 3 轮，日志应为 "123" 重复 3 次，验证
 *   时间片轮转让各任务交替推进。 */
static void test_parallel_output(void)
{
    tf_begin("ros/多任务并行输出");

    s_parallel_len = 0;
    memset(s_parallel_log, 0, sizeof(s_parallel_log));

    TF_CHECK_INT(ros_task_create(&s_par1, "P1", 4, parallel_entry,
                                 (void *)(intptr_t)1,
                                 s_par_stack1, sizeof(s_par_stack1)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_par2, "P2", 4, parallel_entry,
                                 (void *)(intptr_t)2,
                                 s_par_stack2, sizeof(s_par_stack2)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_par3, "P3", 4, parallel_entry,
                                 (void *)(intptr_t)3,
                                 s_par_stack3, sizeof(s_par_stack3)), ROS_OK);

    ros_sleep_ms(1U);

    s_parallel_log[s_parallel_len] = '\0';
    TF_CHECK_STR(s_parallel_log, "123123123");

    tf_end();
}

/* 用例：任务通知（含可选模式）
 * 断言意图：NULL 目标被拒；notify 后 wait 取回原值，随后再 wait 超时（值已被
 *   消费）；开启 ROS_USE_NOTIFY 时验证 clear 生效；开启模式时验证 OVERWRITE
 *   覆盖、NO_OVERWRITE 返回 ROS_BUSY、SET_BITS 按位或得 0xA5、INCREMENT 自增
 *   得 0xA6。 */
static void test_notify(void)
{
    ros_task_t *self = ros_current();
    uint32_t value = 0U;

    tf_begin("ros/任务通知");

    TF_CHECK_INT(ros_task_notify(NULL, 1U), ROS_INVALID_PARAM);

    TF_CHECK_INT(ros_task_notify(self, 0x5A5AU), ROS_OK);
    TF_CHECK_INT(ros_task_wait_notify(self, ROS_TIMEOUT_NONE, &value), ROS_OK);
    TF_CHECK_INT(value, 0x5A5A);

    /* 已消费：再次等待应超时 */
    TF_CHECK_INT(ros_task_wait_notify(self, ROS_TIMEOUT_NONE, &value), ROS_TIMEOUT);

#if ROS_USE_NOTIFY
    TF_CHECK_INT(ros_task_notify(self, 0x11U), ROS_OK);
    ros_task_notify_clear(self);
    TF_CHECK_INT(ros_task_wait_notify(self, ROS_TIMEOUT_NONE, &value), ROS_TIMEOUT);

#if ROS_USE_NOTIFY_MODES
    /* 通知模式：不覆盖 / 按位或 / 自增 */
    TF_CHECK_INT(ros_task_notify_ex(self, 0xA0U, ROS_NOTIFY_OVERWRITE), ROS_OK);
    TF_CHECK_INT(ros_task_notify_ex(self, 0x0FU, ROS_NOTIFY_NO_OVERWRITE), ROS_BUSY);
    TF_CHECK_INT(ros_task_notify_ex(self, 0x05U, ROS_NOTIFY_SET_BITS), ROS_OK);
    TF_CHECK_INT(ros_task_wait_notify(self, ROS_TIMEOUT_NONE, &value), ROS_OK);
    TF_CHECK_INT(value, 0xA5U);
    TF_CHECK_INT(ros_task_notify_ex(self, 0U, ROS_NOTIFY_INCREMENT), ROS_OK);
    TF_CHECK_INT(ros_task_wait_notify(self, ROS_TIMEOUT_NONE, &value), ROS_OK);
    TF_CHECK_INT(value, 0xA6U);
#endif
#endif

    tf_end();
}

/* 用例：优先级动态调整
 * 断言意图：set_priority 同时更新 priority 与 base_priority；IDLE 与 NULL
 *   参数被拒；再次设置回 5 生效。 */
static void test_priority_set(void)
{
    tf_begin("ros/优先级动态调整");

    TF_CHECK_INT(ros_task_create(&s_prio_task, "prio", 5U, prio_entry, NULL,
                                 s_prio_stack, sizeof(s_prio_stack)), ROS_OK);

    TF_CHECK_INT(ros_task_set_priority(&s_prio_task, 6U), ROS_OK);
    TF_CHECK_INT(s_prio_task.priority, 6);
    TF_CHECK_INT(s_prio_task.base_priority, 6);

    TF_CHECK_INT(ros_task_set_priority(&s_prio_task, ROS_PRIORITY_IDLE),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_task_set_priority(NULL, 3U), ROS_INVALID_PARAM);

    TF_CHECK_INT(ros_task_set_priority(&s_prio_task, 5U), ROS_OK);
    TF_CHECK_INT(s_prio_task.priority, 5);

    tf_end();
}

/* ============================== 入口 ============================== */

/* 任务测试入口：依次运行全部用例 */
void ros_test_task(void)
{
    test_task_create();
    test_tick_sleep();
    test_round_robin();
    test_priority();
    test_task_exit();
    test_parallel_output();
    test_notify();
    test_priority_set();
}
