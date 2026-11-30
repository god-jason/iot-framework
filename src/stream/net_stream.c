/*
 * net_stream.c - TCP 网络字节流（net_* 适配）
 */

#include "net_stream.h"

#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int ns_read(stream_t *s, void *buf, uint32_t len)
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
     * 注意 ML307 后端在无数据时会一直泵 AT 直到 timeout_ms，因此这里的 0
     * 意味着"已经等满 ns->timeout_ms"，不是立即返回。
     */
    n = net_recv(ns->sock, buf, len, ns->timeout_ms);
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

/* 运行时调整读超时：供 Modbus 等协议层在"首字节/后续字节"间切换等待时间 */
static int ns_set_timeout(stream_t *s, uint32_t timeout_ms)
{
    net_stream_t *ns = (net_stream_t *)s;

    if (ns == NULL) {
        return -1;
    }
    net_stream_set_timeout(ns, timeout_ms);
    return 0;
}

static void net_bind(net_stream_t *ns, net_sock_t *sock, uint32_t timeout_ms,
                     bool owns)
{
    ns->sock = sock;
    ns->owns = owns;
    ns->timeout_ms = timeout_ms;
    ns->opened = true;
    ns->base.read = ns_read;
    ns->base.write = ns_write;
    ns->base.close = ns_close_cb;
    ns->base.user = ns;
    ns->base.set_timeout = ns_set_timeout;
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
    net_bind(ns, &ns->owned, (conn_timeout_ms != 0U) ? conn_timeout_ms : 100U,
             true);
    return 0;
}

int net_stream_attach(net_stream_t *ns, net_sock_t *sock, uint32_t timeout_ms)
{
    if (ns == NULL || sock == NULL) {
        return -1;
    }
    memset(ns, 0, sizeof(*ns));
    net_bind(ns, sock, timeout_ms, false);   /* 不接管所有权 */
    return 0;
}

void net_stream_set_timeout(net_stream_t *ns, uint32_t recv_timeout_ms)
{
    if (ns != NULL) {
        ns->timeout_ms = recv_timeout_ms;
    }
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

stream_t *net_stream_io(net_stream_t *ns)
{
    return (ns != NULL) ? &ns->base : NULL;
}
