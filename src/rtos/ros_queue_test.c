/*
 * ros_queue_test.c - 消息队列测试（对应 ros_queue.c）
 *
 * 覆盖：初始化校验、FIFO、满/空超时、阻塞收发、发送阻塞超时、
 *       FromISR 非阻塞、生产消费综合。
 */

#include "test.h"
#include "ros.h"
#include "common.h"

static ros_queue_t s_q;
static uint8_t s_qbuf[4 * sizeof(uint32_t)];
static ros_sem_t s_done;

static ros_task_t s_producer;
static ros_task_t s_prod1;
static ros_task_t s_prod2;
static ros_task_t s_consumer;
static uint8_t s_producer_stack[2048];
static uint8_t s_prod_stack1[2048];
static uint8_t s_prod_stack2[2048];
static uint8_t s_consumer_stack[2048];

static volatile uint32_t s_total;
static volatile uint32_t s_count;

/* 生产者任务：连续发送 1..8，用于验证接收方阻塞唤醒
 * 说明：队列深度不足时 send 会在 200ms 超时内阻塞等待消费者腾空。 */
static void producer_entry(void *arg)
{
    uint32_t i;

    (void)arg;
    for (i = 1U; i <= 8U; i++) {
        (void)ros_queue_send(&s_q, &i, 200U);
    }
}

/* 生产者 1：发送 1..5，每个 1000ms 超时
 * 说明：与 prod2 并发向同一队列投递，验证多生产者下的顺序与完整性。 */
static void prod1_entry(void *arg)
{
    uint32_t i;

    (void)arg;
    for (i = 1U; i <= 5U; i++) {
        (void)ros_queue_send(&s_q, &i, 1000U);
    }
}

/* 生产者 2：发送 1..5，与生产者 1 竞争同一队列
 * 说明：超时设置足够长，正常情况下不应丢消息。 */
static void prod2_entry(void *arg)
{
    uint32_t i;

    (void)arg;
    for (i = 1U; i <= 5U; i++) {
        (void)ros_queue_send(&s_q, &i, 1000U);
    }
}

/* 消费者任务：接收 10 条并累加，完成后通知主任务
 * 说明：每次 recv 带 1000ms 超时；s_total 累加值、s_count 计数，供主任务
 *   校验数据完整且不重复、不丢失。 */
static void consumer_entry(void *arg)
{
    uint32_t i;
    uint32_t v;

    (void)arg;
    for (i = 0U; i < 10U; i++) {
        v = 0U;
        if (ros_queue_recv(&s_q, &v, 1000U) == ROS_OK) {
            s_total += v;
            s_count++;
        }
    }
    (void)ros_sem_give(&s_done);
}

/* 用例：初始化参数校验与 FIFO 语义
 * 断言意图：NULL 队列/缓冲、元素大小 0、深度 0 均被拒；成功初始化后 depth
 *   正确；满时非阻塞 send 返回 ROS_TIMEOUT；按 1→3 入队后按同样顺序出队，
 *   空时非阻塞 recv 返回 ROS_TIMEOUT（验证 FIFO 与满/空边界）。 */
static void test_queue_init(void)
{
    uint32_t v = 0U;

    tf_begin("ros/队列-初始化与 FIFO");

    TF_CHECK_INT(ros_queue_init(NULL, s_qbuf, 4U, 3U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_init(&s_q, NULL, 4U, 3U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, 0U, 3U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, 4U, 0U), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, sizeof(uint32_t), 3U), ROS_OK);
    TF_CHECK_INT(s_q.depth, 3);

    v = 1U; TF_CHECK_INT(ros_queue_send(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    v = 2U; TF_CHECK_INT(ros_queue_send(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    v = 3U; TF_CHECK_INT(ros_queue_send(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    /* 满：非阻塞发送立即失败 */
    v = 4U; TF_CHECK_INT(ros_queue_send(&s_q, &v, ROS_TIMEOUT_NONE), ROS_TIMEOUT);

    v = 0U;
    TF_CHECK_INT(ros_queue_recv(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(v, 1U);
    TF_CHECK_INT(ros_queue_recv(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(v, 2U);
    TF_CHECK_INT(ros_queue_recv(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(v, 3U);
    /* 空：非阻塞接收立即失败 */
    TF_CHECK_INT(ros_queue_recv(&s_q, &v, ROS_TIMEOUT_NONE), ROS_TIMEOUT);

    tf_end();
}

/* 用例：非法对象与 NULL 数据指针
 * 断言意图：未初始化（全零）队列对象与 NULL 数据指针的 send/recv 都应返回
 *   ROS_INVALID_PARAM，避免解引用野指针。 */
static void test_queue_invalid(void)
{
    uint32_t v = 0U;
    ros_queue_t bad;

    tf_begin("ros/队列-非法参数");

    memset(&bad, 0, sizeof(bad));
    TF_CHECK_INT(ros_queue_send(&bad, &v, ROS_TIMEOUT_NONE), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_recv(&bad, &v, ROS_TIMEOUT_NONE), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_send(&s_q, NULL, ROS_TIMEOUT_NONE), ROS_INVALID_PARAM);
    TF_CHECK_INT(ros_queue_recv(&s_q, NULL, ROS_TIMEOUT_NONE), ROS_INVALID_PARAM);

    tf_end();
}

/* 用例：接收方阻塞等待生产方
 * 断言意图：队列深度 2、生产者快速发送 1..8；主任务阻塞 recv，应依次收到
 *   1..8，证明生产者在队列满时阻塞、被消费后继续推进且数据不乱序。 */
static void test_queue_blocking(void)
{
    uint32_t v;
    int i;

    tf_begin("ros/队列-阻塞收发");

    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, sizeof(uint32_t), 2U), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_producer, "producer", 2, producer_entry,
                                 NULL, s_producer_stack,
                                 sizeof(s_producer_stack)), ROS_OK);

    for (i = 1; i <= 8; i++) {
        v = 0U;
        TF_CHECK_INT(ros_queue_recv(&s_q, &v, 200U), ROS_OK);
        TF_CHECK_INT(v, (uint32_t)i);
    }

    tf_end();
}

/* 用例：满队列阻塞发送的超时
 * 断言意图：先填满深度 1 的队列，再以 5 tick 超时 send，应返回 ROS_TIMEOUT，
 *   且实际耗时 >= 5 tick（验证超时按 tick 生效而非立即失败）。 */
static void test_queue_send_timeout(void)
{
    uint32_t v = 0U;
    uint32_t t0;

    tf_begin("ros/队列-发送超时");

    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, sizeof(uint32_t), 1U), ROS_OK);
    TF_CHECK_INT(ros_queue_send(&s_q, &v, ROS_TIMEOUT_NONE), ROS_OK);

    t0 = ros_tick_get();
    v = 1U;
    TF_CHECK_INT(ros_queue_send(&s_q, &v, 5U), ROS_TIMEOUT);
    TF_CHECK((ros_tick_get() - t0) >= 5U);

    tf_end();
}

/* 用例：中断上下文的非阻塞发送
 * 断言意图：FromISR 版本在空/未满时返回 ROS_OK；队列满时必须立即返回
 *   ROS_TIMEOUT 而绝不阻塞（中断中不可睡眠）。 */
static void test_queue_from_isr(void)
{
    uint32_t msg = 0x1234U;
    uint32_t out = 0U;
    uint32_t i;

    tf_begin("ros/队列-FromISR");

    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, sizeof(uint32_t), 4U), ROS_OK);
    TF_CHECK_INT(ros_queue_send_from_isr(&s_q, &msg, NULL), ROS_OK);
    TF_CHECK_INT(ros_queue_recv(&s_q, &out, ROS_TIMEOUT_NONE), ROS_OK);
    TF_CHECK_INT(out, 0x1234);

    for (i = 0U; i < 4U; i++) {
        TF_CHECK_INT(ros_queue_send_from_isr(&s_q, &msg, NULL), ROS_OK);
    }
    /* 满时绝不阻塞 */
    TF_CHECK_INT(ros_queue_send_from_isr(&s_q, &msg, NULL), ROS_TIMEOUT);

    tf_end();
}

/* 用例：多生产者 + 单消费者综合
 * 断言意图：两生产者各发 1..5，消费者收满 10 条后通知；断言条数 10、总和
 *   30（(1+2+3+4+5)*2），验证并发下无丢失、无重复。 */
static void test_queue_multi_task(void)
{
    tf_begin("ros/队列-生产消费综合");

    s_total = 0U;
    s_count = 0U;

    TF_CHECK_INT(ros_queue_init(&s_q, s_qbuf, sizeof(uint32_t), 2U), ROS_OK);
    TF_CHECK_INT(ros_sem_init(&s_done, 0U), ROS_OK);

    TF_CHECK_INT(ros_task_create(&s_consumer, "consumer", 2, consumer_entry,
                                 NULL, s_consumer_stack,
                                 sizeof(s_consumer_stack)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_prod1, "prod1", 3, prod1_entry, NULL,
                                 s_prod_stack1, sizeof(s_prod_stack1)), ROS_OK);
    TF_CHECK_INT(ros_task_create(&s_prod2, "prod2", 3, prod2_entry, NULL,
                                 s_prod_stack2, sizeof(s_prod_stack2)), ROS_OK);

    TF_CHECK_INT(ros_sem_take(&s_done, 3000U), ROS_OK);
    TF_CHECK_INT((int)s_count, 10);
    TF_CHECK_INT((int)s_total, 30);      /* (1+2+3+4+5) * 2 */

    tf_end();
}

/* 消息队列测试入口：依次运行全部用例 */
void ros_test_queue(void)
{
    test_queue_init();
    test_queue_invalid();
    test_queue_blocking();
    test_queue_send_timeout();
    test_queue_from_isr();
    test_queue_multi_task();
}
