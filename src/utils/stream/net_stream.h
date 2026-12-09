/*
 * net_stream.h - TCP 网络字节流（net_* 适配）
 *
 * 把一条 TCP 连接包装成 stream_t：
 *   - 读：net_recv，超时由 stream_read 的 timeout 参数决定
 *         （0 = 只取已缓存数据），无数据返回 0，断开返回 -1；
 *   - 写：net_send 循环发满（处理短写）；
 *   - 关：仅当连接由本对象建立时才 net_close。
 *
 * 两种用法：
 *   1) net_stream_open()   由本对象建立/关闭连接；
 *   2) net_stream_attach() 直接嵌入外部已有的 net_sock_t（close 只解绑）。
 */

#ifndef NET_STREAM_H
#define NET_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "net.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t    base;         /* 必须是第一个成员（便于强转） */
    net_sock_t *sock;         /* 指向的连接（自有或外部嵌入） */
    net_sock_t  owned;        /* net_stream_open 时使用 */
    bool        owns;         /* close 时是否需要 net_close */
    bool        opened;
} net_stream_t;

/* 建立 TCP 连接；conn_timeout_ms 为连接超时 */
int  net_stream_open(net_stream_t *ns, const char *host, uint16_t port,
                     uint32_t conn_timeout_ms);

/*
 * 直接嵌入一个已经建立好的连接：
 *   - 不接管所有权，net_stream_close() 只解绑。
 */
int  net_stream_attach(net_stream_t *ns, net_sock_t *sock);

bool net_stream_opened(const net_stream_t *ns);

/* 关闭（可重复调用）；外部嵌入的连接只解绑不关闭 */
void net_stream_close(net_stream_t *ns);

#ifdef __cplusplus
}
#endif

#endif /* NET_STREAM_H */
