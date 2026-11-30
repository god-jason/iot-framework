/*
 * net_stream_test.c - TCP 网络流测试（本地回环 echo 服务端）
 *
 * 覆盖：
 *   - net_stream_open：连接、写、读回显、读超时返回 0；
 *   - net_stream_close：关闭本对象建立的连接；
 *   - net_stream_attach：嵌入外部连接，close 只解绑（连接仍可继续用）；
 *   - 非法参数。
 */

#include "test.h"
#include "net.h"
#include "net_stream.h"
#include "net_test_util.h"

#include <string.h>

#define NET_STREAM_TEST_PORT  18085U

static void echo_server(intptr_t fd, void *user)
{
    uint8_t buf[128];
    int n;

    (void)user;
    for (;;) {
        n = ntu_recv_some(fd, buf, sizeof(buf));
        if (n <= 0) {
            break;
        }
        if (ntu_send_all(fd, buf, (uint32_t)n) != n) {
            break;
        }
    }
}

void ut_net_stream(void)
{
    net_stream_t ns;
    net_sock_t sock;
    ntu_server_t srv;
    stream_t *io;
    char buf[32];

    tf_begin("stream/net");

    TF_CHECK_INT(net_init(), NET_OK);
    TF_CHECK(ntu_server_start(&srv, NET_STREAM_TEST_PORT, echo_server, NULL));

    /* ---------- 非法参数 ---------- */
    TF_CHECK_INT(net_stream_open(NULL, "127.0.0.1", NET_STREAM_TEST_PORT, 1000U), -1);
    TF_CHECK_INT(net_stream_open(&ns, NULL, NET_STREAM_TEST_PORT, 1000U), -1);
    TF_CHECK_INT(net_stream_open(&ns, "127.0.0.1", 0U, 1000U), -1);
    TF_CHECK_INT(net_stream_attach(&ns, NULL, 1000U), -1);

    /* ---------- open 路径：写 + 读回显 ---------- */
    TF_CHECK_INT(net_stream_open(&ns, "127.0.0.1", NET_STREAM_TEST_PORT,
                                 2000U), 0);
    TF_CHECK(net_stream_opened(&ns));
    io = net_stream_io(&ns);
    TF_CHECK(io != NULL);

    TF_CHECK_INT(stream_write(io, "abc", 3U), 3);
    memset(buf, 0, sizeof(buf));
    TF_CHECK_INT(stream_read(io, buf, sizeof(buf)), 3);
    TF_CHECK(memcmp(buf, "abc", 3U) == 0);

    /* 无后续数据：读超时返回 0（不是 -1） */
    net_stream_set_timeout(&ns, 50U);
    TF_CHECK_INT(stream_read(io, buf, sizeof(buf)), 0);

    net_stream_close(&ns);
    TF_CHECK(!net_stream_opened(&ns));
    net_stream_close(&ns);                       /* 可重复调用 */

    /* ---------- attach 路径：close 只解绑 ---------- */
    TF_CHECK_INT(net_open(&sock, NET_TCP, "127.0.0.1", NET_STREAM_TEST_PORT,
                          2000U), NET_OK);
    TF_CHECK_INT(net_stream_attach(&ns, &sock, 2000U), 0);
    io = net_stream_io(&ns);
    TF_CHECK_INT(stream_puts(io, "hi"), 2);
    memset(buf, 0, sizeof(buf));
    TF_CHECK_INT(stream_read(io, buf, sizeof(buf)), 2);
    TF_CHECK(memcmp(buf, "hi", 2U) == 0);

    net_stream_close(&ns);
    TF_CHECK(net_is_open(&sock));                /* 外部连接未被关闭 */
    TF_CHECK_INT(net_close(&sock), NET_OK);

    ntu_server_stop(&srv);
    TF_CHECK_INT(net_deinit(), NET_OK);

    tf_end();
}
