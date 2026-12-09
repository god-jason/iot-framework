/*
 * ros_sem_test.c - 信号量测试（对应 ros_sem.c）
 *
 * 覆盖：计数语义、阻塞唤醒与直接交接、等待超时、计数器上限、FromISR。
 */

#include "test.h"
#include "ros.h"
#include "common.h"

static ros_sem_t s_sem;
static ros_task_t s_giver;
static uint8_t s_giver_stack[2048];
static volatile uint32_t s_give_count;

/* 辅助任务：延迟 2 tick 后 give 一次信号量
 * 说明：用于让主任务先进入 sem_take 阻塞，再由本任务唤醒，验证直接交接。 */
static void giver_entry(void *arg)
{
    (void)arg;
    ros_sleep_ms(2);
    s_give_count++;
    (void)ros_sem_give(&s_sem);
}

/* 用例：初始化校验与计数语义
 * 断言意图：NULL 初始化被拒；初值 1 时 take 成功并计数减到 0，再 take 非阻塞
 *   超时；give 后计数回到 1；未初始化对象 take/give 返回 ROS_INVALID_PARAM。 */
static void test_sem_basic(void)
{
    tf_begin("ros/信号量-计数语义");

    TF_CHECK_INT(ros_sem_init(NULL, 1U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_sem_init(&s_sem, 1U), ROS_OK);

    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(s_sem.count, 0);
    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_TIMEOUT);

    TF_CHECK_INT(ros_sem_give(&s_sem), ROS_OK);
    TF_CHECK_INT(s_sem.count, 1);
    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_TIMEOUT);

    /* 未初始化对象应被拒绝 */
    {
        ros_sem_t bad;
        memset(&bad, 0, sizeof(bad));
        TF_CHECK_INT(ros_sem_take(&bad, ROS_TIMEOUT_NONE), ROS_INVALID_PARAM);
        TF_CHECK_INT(ros_sem_give(&bad), ROS_INVALID_PARAM);
    }

    tf_end();
}

/* 用例：计数累加与上限
 * 断言意图：初值 0 连续 give 5 次后计数应为 5（计数型信号量），随后 5 次
 *   take 全部成功、第 6 次非阻塞 take 超时。 */
static void test_sem_count_limit(void)
{
    uint32_t i;

    tf_begin("ros/信号量-计数上限");

    TF_CHECK_INT(ros_sem_init(&s_sem, 0U), ROS_OK);
    for (i = 0; i < 5U; i++) {
        TF_CHECK_INT(ros_sem_give(&s_sem), ROS_OK);
    }
    TF_CHECK_INT(s_sem.count, 5);
    for (i = 0; i < 5U; i++) {
        TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_OK);
    }
    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_TIMEOUT);

    tf_end();
}

/* 用例：阻塞等待与直接交接
 * 断言意图：主任务在空信号量上阻塞，辅助任务延迟后 give，主任务应在 >=2
 *   tick 后被唤醒（s_give_count=1）；直接交接时计数保持 0，不残留令牌。 */
static void test_sem_block(void)
{
    uint32_t t0;

    tf_begin("ros/信号量-阻塞唤醒");

    s_give_count = 0U;
    TF_CHECK_INT(ros_sem_init(&s_sem, 0U), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_giver, "giver", 2, giver_entry, NULL,
                                 s_giver_stack, sizeof(s_giver_stack)),
                 ROS_OK);

    t0 = ros_tick_get();
    TF_CHECK_INT(ros_sem_take(&s_sem, 100U), ROS_OK);
    TF_CHECK((ros_tick_get() - t0) >= 2U);
    TF_CHECK_INT(s_give_count, 1);
    /* 直接交接：计数保持 0 */
    TF_CHECK_INT(s_sem.count, 0);

    tf_end();
}

/* 用例：等待超时
 * 断言意图：空信号量上以 5 tick 超时 take，应返回 ROS_TIMEOUT，且实际等待
 *   >= 5 tick，验证超时不会提前返回或永久阻塞。 */
static void test_sem_timeout(void)
{
    uint32_t t0;

    tf_begin("ros/信号量-等待超时");

    TF_CHECK_INT(ros_sem_init(&s_sem, 0U), ROS_OK);
    t0 = ros_tick_get();
    TF_CHECK_INT(ros_sem_take(&s_sem, 5U), ROS_TIMEOUT);
    TF_CHECK((ros_tick_get() - t0) >= 5U);

    tf_end();
}

/* 用例：中断上下文 give
 * 断言意图：FromISR give 在无阻塞者时返回 ROS_OK 且 need_yield 为 false、
 *   计数变为 1；NULL 句柄返回 ROS_INVALID_PARAM。 */
static void test_sem_from_isr(void)
{
    bool need_yield = false;

    tf_begin("ros/信号量-FromISR");

    TF_CHECK_INT(ros_sem_init(&s_sem, 0U), ROS_OK);
    TF_CHECK_INT(ros_sem_give_from_isr(&s_sem, &need_yield), ROS_OK);
    TF_CHECK(!need_yield);
    TF_CHECK_INT(s_sem.count, 1);
    TF_CHECK_INT(ros_sem_take(&s_sem, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(ros_sem_give_from_isr(NULL, &need_yield), ROS_INVALID_PARAM);

    tf_end();
}

/* 信号量测试入口：依次运行全部用例 */
void ros_test_sem(void)
{
    test_sem_basic();
    test_sem_count_limit();
    test_sem_block();
    test_sem_timeout();
    test_sem_from_isr();
}
