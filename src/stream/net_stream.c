/*
 * net_stream.c - TCP 网络字节流（net_* 适配）
 */

#include "net_stream.h"

#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

/* 读：timeout_ms 为 0 时只取已缓存/已就绪的数据，否则最多等待指定毫秒 */
static int ns_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    net_stream_t *ns = (net_stream_t *)s;
    int n;

    if (ns == NULL || !ns->opened || ns->sock == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    /*
     * net_recv 的三态映射：
     *   >0 数据长度        -> 原样返回；
     *   ==0 超时           -> 0（本轮无数据，调用方可重试）；
     *   <0 对端关闭/错误    -> -1（stream 约定 <0 = EOF）。
     * 注意 ML307 后端在无数据时会一直泵 AT 直到 timeout_ms：timeout_ms 非 0
     * 时的 0 返回值意味着"已经等满 timeout_ms"，而 timeout_ms 为 0 时立即返回。
     */
    n = net_recv(ns->sock, buf, len, timeout_ms);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        return 0;                           /* 超时：本轮无数据 */
    }
    return -1;                              /* 对端关闭 / 错误 */
}

static int ns_write(stream_t *s, const void *buf, uint32_t len)
{
    net_stream_t *ns = (net_stream_t *)s;
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t sent = 0U;

    if (ns == NULL || !ns->opened || ns->sock == NULL || buf == NULL) {
        return -1;
    }
    while (sent < len) {
        int n = net_send(ns->sock, p + sent, len - sent);

        if (n <= 0) {
            return (sent > 0U) ? (int)sent : -1;   /* 短写：如实返回 */
        }
        sent += (uint32_t)n;
    }
    return (int)sent;
}

static int ns_close_cb(stream_t *s)
{
    net_stream_close((net_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void net_bind(net_stream_t *ns, net_sock_t *sock, bool owns)
{
    ns->sock = sock;
    ns->owns = owns;
    ns->opened = true;
    ns->base.read = ns_read;
    ns->base.write = ns_write;
    ns->base.close = ns_close_cb;
    ns->base.user = ns;
}

int net_stream_open(net_stream_t *ns, const char *host, uint16_t port,
                    uint32_t conn_timeout_ms)
{
    int rc;

    if (ns == NULL || host == NULL || port == 0U) {
        return -1;
    }
    memset(ns, 0, sizeof(*ns));
    rc = net_open(&ns->owned, NET_TCP, host, port,
                  (conn_timeout_ms != 0U) ? conn_timeout_ms : 1000U);
    if (rc != NET_OK) {
        return -1;
    }
    net_bind(ns, &ns->owned, true);
    return 0;
}

int net_stream_attach(net_stream_t *ns, net_sock_t *sock)
{
    if (ns == NULL || sock == NULL) {
        return -1;
    }
    memset(ns, 0, sizeof(*ns));
    net_bind(ns, sock, false);               /* 不接管所有权 */
    return 0;
}

bool net_stream_opened(const net_stream_t *ns)
{
    return (ns != NULL) && ns->opened;
}

void net_stream_close(net_stream_t *ns)
{
    if (ns == NULL || !ns->opened) {
        return;
    }
    if (ns->owns && ns->sock != NULL) {
        (void)net_close(ns->sock);
    }
    ns->sock = NULL;
    ns->opened = false;
    ns->owns = false;
}
