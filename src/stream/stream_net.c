/*
 * stream_net.c - TCP 网络字节流（net_* 适配）
 */

#include "stream_net.h"

#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int snet_read(stream_t *s, void *buf, uint32_t len)
{
    stream_net_t *ns = (stream_net_t *)s;
    int n;

    if (ns == NULL || !ns->opened || ns->sock == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    n = net_recv(ns->sock, buf, len, ns->timeout_ms);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        return 0;                           /* 超时：本轮无数据 */
    }
    return -1;                              /* 对端关闭 / 错误 */
}

static int snet_write(stream_t *s, const void *buf, uint32_t len)
{
    stream_net_t *ns = (stream_net_t *)s;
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

static int snet_close_cb(stream_t *s)
{
    stream_net_close((stream_net_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void net_bind(stream_net_t *ns, net_sock_t *sock, uint32_t timeout_ms,
                     bool owns)
{
    ns->sock = sock;
    ns->owns = owns;
    ns->timeout_ms = timeout_ms;
    ns->opened = true;
    ns->base.read = snet_read;
    ns->base.write = snet_write;
    ns->base.close = snet_close_cb;
    ns->base.user = ns;
}

int stream_net_open(stream_net_t *ns, const char *host, uint16_t port,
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
    net_bind(ns, &ns->owned, (conn_timeout_ms != 0U) ? conn_timeout_ms : 100U,
             true);
    return 0;
}

int stream_net_attach(stream_net_t *ns, net_sock_t *sock, uint32_t timeout_ms)
{
    if (ns == NULL || sock == NULL) {
        return -1;
    }
    memset(ns, 0, sizeof(*ns));
    net_bind(ns, sock, timeout_ms, false);   /* 不接管所有权 */
    return 0;
}

void stream_net_set_timeout(stream_net_t *ns, uint32_t recv_timeout_ms)
{
    if (ns != NULL) {
        ns->timeout_ms = recv_timeout_ms;
    }
}

bool stream_net_opened(const stream_net_t *ns)
{
    return (ns != NULL) && ns->opened;
}

void stream_net_close(stream_net_t *ns)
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

stream_t *stream_net_stream(stream_net_t *ns)
{
    return (ns != NULL) ? &ns->base : NULL;
}
