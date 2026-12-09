/*
 * ros_timers_test.c - 软件定时器测试（对应 ros_timers.c）
 *
 * 覆盖：单次/周期/停止、参数校验、多周期并行、运行中重启、
 *       同一时刻按启动顺序回调。
 */

#include "test.h"
#include "ros.h"
#include "common.h"

static ros_timer_t s_fast;
static ros_timer_t s_slow;
static ros_timer_t s_ord1;
static ros_timer_t s_ord2;

static volatile uint32_t s_one;
static volatile uint32_t s_periodic;
static volatile uint32_t s_fast_count;
static volatile uint32_t s_slow_count;

static char s_order[8];
static int s_order_len;

/* 通用计数回调：把 arg 指向的 volatile 计数加一 */
static void count_cb(void *arg)
{
    (*(volatile uint32_t *)arg)++;
}

/* 快速周期定时器回调：统计 5ms 触发次数 */
static void fast_cb(void *arg)
{
    (void)arg;
    s_fast_count++;
}

/* 慢速周期定时器回调：统计 7ms 触发次数 */
static void slow_cb(void *arg)
{
    (void)arg;
    s_slow_count++;
}

/* 顺序记录回调：把 arg 编码的字符按触发顺序写入 s_order */
static void order_cb(void *arg)
{
    char c = (char)(intptr_t)arg;

    if (s_order_len < (int)sizeof(s_order) - 1) {
        s_order[s_order_len++] = c;
    }
}

#if ROS_USE_TIMER_TASK
static const char *s_cb_task_name;

/* 回调上下文探测：记录回调执行时 ros_current() 的任务名
 * 说明：在 ROS_USE_TIMER_TASK 下，回调应在专用 "timer" 任务中执行。 */
static void context_cb(void *arg)
{
    ros_task_t *cur;

    (void)arg;
    cur = ros_current();
    s_cb_task_name = (cur != NULL) ? cur->name : NULL;
}
#endif

/* 用例：初始化与启动/停止参数校验
 * 断言意图：NULL 定时器/回调、周期 0 被拒；合法初始化后 running 为 false、
 *   period/name 正确；start(NULL)/start(周期 0)/stop(NULL) 均返回非法参数。 */
static void test_timer_init(void)
{
    ros_timer_t t;

    tf_begin("ros/定时器-初始化校验");

    TF_CHECK_INT(ros_timer_init(NULL, "t", count_cb, NULL, 10U, false),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_timer_init(&t, "t", NULL, NULL, 10U, false),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_timer_init(&t, "t", count_cb, NULL, 0U, false),
                 ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_timer_init(&t, "t", count_cb, NULL, 10U, false), ROS_OK);
    TF_CHECK(!t.running);
    TF_CHECK_INT(t.period, 10);
    TF_CHECK_STR(t.name, "t");

    TF_CHECK_INT(ros_timer_start(NULL, 10U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_timer_start(&t, 0U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_timer_stop(NULL), ROS_INVALID_PARAM);

    tf_end();
}

/* 用例：单次触发后自动停止
 * 断言意图：10ms 单次定时器在 15ms 后计数为 1 且 running 变 false；再等 20ms
 *   计数仍为 1，证明不会重复触发。 */
static void test_timer_once(void)
{
    ros_timer_t one;

    tf_begin("ros/定时器-单次触发");

    s_one = 0U;
    TF_CHECK_INT(ros_timer_init(&one, "one", count_cb, (void *)&s_one,
                                10U, false), ROS_OK);
    TF_CHECK_INT(ros_timer_start(&one, 10U), ROS_OK);
    TF_CHECK(one.running);

    ros_sleep_ms(15U);
    TF_CHECK_INT((int)s_one, 1);
    TF_CHECK(!one.running);          /* 单次触发后自动停止 */

    ros_sleep_ms(20U);
    TF_CHECK_INT((int)s_one, 1);

    tf_end();
}

/* 用例：周期触发与停止
 * 断言意图：10ms 周期定时器运行 35ms 后至少触发 3 次；stop 后 running=false，
 *   再等 30ms 计数保持不变，证明停止后不再产生回调。 */
static void test_timer_periodic(void)
{
    ros_timer_t period;

    tf_begin("ros/定时器-周期与停止");

    s_periodic = 0U;
    TF_CHECK_INT(ros_timer_init(&period, "period", count_cb,
                                (void *)&s_periodic, 10U, true), ROS_OK);
    TF_CHECK_INT(ros_timer_start(&period, 10U), ROS_OK);
    ros_sleep_ms(35U);
    TF_CHECK_INT(ros_timer_stop(&period), ROS_OK);
    TF_CHECK(!period.running);
    TF_CHECK(s_periodic >= 3U);

    {
        uint32_t snapshot = s_periodic;
        ros_sleep_ms(30U);
        TF_CHECK_INT((int)s_periodic, (int)snapshot);   /* 停止后不再触发 */
    }

    tf_end();
}

/* 用例：多个周期定时器并行
 * 断言意图：5ms 与 7ms 两个周期定时器同时运行 35ms，分别触发 7 次与 5 次，
 *   验证互不干扰；多睡 1ms 以确保到期回调在任务模式下已清空队列再停止。 */
static void test_timer_multi(void)
{
    tf_begin("ros/定时器-多周期并行");

    s_fast_count = 0U;
    s_slow_count = 0U;

    TF_CHECK_INT(ros_timer_init(&s_fast, "fast", fast_cb, NULL, 5U, true),
                 ROS_OK);
    TF_CHECK_INT(ros_timer_init(&s_slow, "slow", slow_cb, NULL, 7U, true),
                 ROS_OK);
    TF_CHECK_INT(ros_timer_start(&s_fast, 5U), ROS_OK);
    TF_CHECK_INT(ros_timer_start(&s_slow, 7U), ROS_OK);

    ros_sleep_ms(35U);
    /*
     * 任务模式下，35ms 到期的回调可能刚入待执行队列、尚未被定时器任务处理；
     * 再睡 1ms 让高优先级定时器任务先清空队列，再停止定时器。
     */
    ros_sleep_ms(1U);

    TF_CHECK_INT(ros_timer_stop(&s_fast), ROS_OK);
    TF_CHECK_INT(ros_timer_stop(&s_slow), ROS_OK);

    TF_CHECK_INT((int)s_fast_count, 7);   /* 35 / 5 */
    TF_CHECK_INT((int)s_slow_count, 5);   /* 35 / 7 */

    tf_end();
}

/* 用例：运行中重启定时器
 * 断言意图：10ms 周期触发 1 次后以 20ms 重启，应从当前时刻重新计时（25ms 内
 *   只再触发 1 次）且 period 更新为 20；停止后再等不应触发。 */
static void test_timer_restart(void)
{
    tf_begin("ros/定时器-运行中重启");

    s_fast_count = 0U;
    TF_CHECK_INT(ros_timer_init(&s_fast, "restart", fast_cb, NULL, 10U, true),
                 ROS_OK);
    TF_CHECK_INT(ros_timer_start(&s_fast, 10U), ROS_OK);
    ros_sleep_ms(15U);
    TF_CHECK_INT((int)s_fast_count, 1);

    /* 重启：周期改为 20，从当前时刻重新计时 */
    TF_CHECK_INT(ros_timer_start(&s_fast, 20U), ROS_OK);
    ros_sleep_ms(25U);
    TF_CHECK_INT((int)s_fast_count, 2);
    TF_CHECK_INT(s_fast.period, 20);

    TF_CHECK_INT(ros_timer_stop(&s_fast), ROS_OK);
    ros_sleep_ms(30U);
    TF_CHECK_INT((int)s_fast_count, 2);

    tf_end();
}

/* 用例：同一时刻到期的回调顺序
 * 断言意图：两个均为 10ms 的定时器按启动顺序触发，记录应为 "AB"，验证同刻
 *   回调按启动先后排序。 */
static void test_timer_order(void)
{
    tf_begin("ros/定时器-同刻顺序");

    s_order_len = 0;
    memset(s_order, 0, sizeof(s_order));

    TF_CHECK_INT(ros_timer_init(&s_ord1, "ord1", order_cb,
                                (void *)(intptr_t)'A', 10U, false), ROS_OK);
    TF_CHECK_INT(ros_timer_init(&s_ord2, "ord2", order_cb,
                                (void *)(intptr_t)'B', 10U, false), ROS_OK);
    TF_CHECK_INT(ros_timer_start(&s_ord1, 10U), ROS_OK);
    TF_CHECK_INT(ros_timer_start(&s_ord2, 10U), ROS_OK);

    ros_sleep_ms(15U);

    s_order[s_order_len] = '\0';
    TF_CHECK_STR(s_order, "AB");

    tf_end();
}

/* 用例：回调在定时器任务上下文中执行
 * 断言意图：仅在 ROS_USE_TIMER_TASK 下编译；回调内 ros_current() 应为非空且
 *   任务名恰为 "timer"，证明回调不直接在中断或调用者上下文运行。 */
static void test_timer_context(void)
{
#if ROS_USE_TIMER_TASK
    ros_timer_t timer;

    tf_begin("ros/定时器-回调在定时器任务中执行");

    s_cb_task_name = NULL;
    TF_CHECK_INT(ros_timer_init(&timer, "ctx", context_cb, NULL, 5U, false),
                 ROS_OK);
    TF_CHECK_INT(ros_timer_start(&timer, 5U), ROS_OK);
    ros_sleep_ms(15U);

    TF_CHECK(s_cb_task_name != NULL);
    if (s_cb_task_name != NULL) {
        TF_CHECK_STR(s_cb_task_name, "timer");
    }

    tf_end();
#endif
}

/* 软件定时器测试入口：依次运行全部用例 */
void ros_test_timer(void)
{
    test_timer_init();
    test_timer_once();
    test_timer_periodic();
    test_timer_multi();
    test_timer_restart();
    test_timer_order();
    test_timer_context();
}
