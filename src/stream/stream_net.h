/*
 * stream_net.h - TCP 网络字节流（net_* 适配）
 *
 * 把一条 TCP 连接包装成 stream_t：
 *   - 读：net_recv（带接收超时），无数据返回 0，断开返回 -1；
 *   - 写：net_send 循环发满（处理短写）；
 *   - 关：仅当连接由本对象建立时才 net_close。
 *
 * 两种用法：
 *   1) stream_net_open()   由本对象建立/关闭连接；
 *   2) stream_net_attach() 直接嵌入外部已有的 net_sock_t（close 只解绑）。
 */

#ifndef STREAM_NET_H
#define STREAM_NET_H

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
    net_sock_t  owned;        /* stream_net_open 时使用 */
    bool        owns;         /* close 时是否需要 net_close */
    uint32_t    timeout_ms;   /* 读超时（毫秒，0 = 非阻塞探测） */
    bool        opened;
} stream_net_t;

/* 建立 TCP 连接；conn_timeout_ms 为连接超时，读超时默认同值 */
int  stream_net_open(stream_net_t *ns, const char *host, uint16_t port,
                     uint32_t conn_timeout_ms);

/*
 * 直接嵌入一个已经建立好的连接：
 *   - 不接管所有权，stream_net_close() 只解绑；
 *   - timeout_ms 为后续读超时（0 表示非阻塞探测）。
 */
int  stream_net_attach(stream_net_t *ns, net_sock_t *sock, uint32_t timeout_ms);

/* 单独设置读超时（影响 stream_read 的等待时长） */
void stream_net_set_timeout(stream_net_t *ns, uint32_t recv_timeout_ms);

bool stream_net_opened(const stream_net_t *ns);

/* 关闭（可重复调用）；外部嵌入的连接只解绑不关闭 */
void stream_net_close(stream_net_t *ns);

/* 取 stream_t 接口 */
stream_t *stream_net_stream(stream_net_t *ns);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_NET_H */
