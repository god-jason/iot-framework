#ifndef NET_TEST_UTIL_H
#define NET_TEST_UTIL_H

/*
 * net_test_util.h - 网络单测用的本地回环服务端工具（仅测试使用）
 *
 * 在调用线程内完成 socket/bind/listen，另起线程 accept 并处理连接；
 * 一个服务端可顺序处理多个连接，ntu_server_stop() 关闭监听并回收线程。
 */

#include "net.h"

#if defined(ROS_PLATFORM_PC)

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET ntu_fd_t;
#define NTU_INVALID_FD   INVALID_SOCKET
#define ntu_close_fd(fd) closesocket(fd)
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int ntu_fd_t;
#define NTU_INVALID_FD   (-1)
#define ntu_close_fd(fd) close(fd)
#endif

typedef void (*ntu_conn_fn)(intptr_t fd, void *user);

typedef struct {
    intptr_t    listen_fd;
    ntu_conn_fn fn;
    void       *user;
    bool        started;
#if defined(_WIN32)
    HANDLE      thread;
#else
    pthread_t   thread;
#endif
} ntu_server_t;

/*
 * ntu_accept_proc - 回环服务端的 accept 线程体
 * 参数 @arg: ntu_server_t*
 * 返回: Windows 为 0，POSIX 为 NULL（pthread 约定）。
 * 说明: 循环 accept，每个连接交给回调处理，处理完关闭连接；accept 失败
 *       （通常是监听 socket 已被 ntu_server_stop 关闭）时退出线程。
 */
#if defined(_WIN32)
static DWORD WINAPI ntu_accept_proc(LPVOID arg)
#else
static void *ntu_accept_proc(void *arg)
#endif
{
    ntu_server_t *srv = (ntu_server_t *)arg;

    for (;;) {
        ntu_fd_t fd = accept((ntu_fd_t)srv->listen_fd, NULL, NULL);

        if (fd == NTU_INVALID_FD) {
            break;
        }
        srv->fn((intptr_t)fd, srv->user);
        ntu_close_fd(fd);
    }
    return 0;
}

/*
 * ntu_server_start - 启动本地回环 TCP 服务器
 * 参数 @srv:  服务器对象（内部清零）
 *      @port: 监听端口
 *      @fn:   连接处理回调（不能为空）
 *      @user: 回调透传参数
 * 返回: true 成功，false 失败（参数非法/初始化或创建线程失败）
 * 说明: 仅绑定 127.0.0.1，设置 SO_REUSEADDR；创建 accept 线程后立即返回。
 *       线程失败时会关闭监听 fd 并清 started，避免资源泄漏。
 */
static inline bool ntu_server_start(ntu_server_t *srv, uint16_t port,
                                    ntu_conn_fn fn, void *user)
{
    struct sockaddr_in addr;
    ntu_fd_t fd;
    int one = 1;

    if (srv == NULL || fn == NULL) {
        return false;
    }
    memset(srv, 0, sizeof(*srv));
#if defined(_WIN32)
    {
        WSADATA data;

        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            return false;
        }
    }
#endif
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == NTU_INVALID_FD) {
        return false;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one,
                     sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, 4) != 0) {
        ntu_close_fd(fd);
        return false;
    }

    srv->listen_fd = (intptr_t)fd;
    srv->fn = fn;
    srv->user = user;
    srv->started = true;
#if defined(_WIN32)
    srv->thread = CreateThread(NULL, 0, ntu_accept_proc, srv, 0, NULL);
    if (srv->thread == NULL) {
        ntu_close_fd(fd);
        srv->started = false;
        return false;
    }
#else
    if (pthread_create(&srv->thread, NULL, ntu_accept_proc, srv) != 0) {
        ntu_close_fd(fd);
        srv->started = false;
        return false;
    }
#endif
    return true;
}

/*
 * ntu_server_stop - 停止本地回环服务器并回收线程
 * 说明: 先关闭监听 fd 使 accept 返回，再等待线程结束（Windows 最多等 5s）；
 *       未启动或 srv 为空时直接返回。
 */
static inline void ntu_server_stop(ntu_server_t *srv)
{
    if (srv == NULL || !srv->started) {
        return;
    }
    /* 关闭监听使 accept 返回，再等待线程结束 */
    ntu_close_fd((ntu_fd_t)srv->listen_fd);
#if defined(_WIN32)
    (void)WaitForSingleObject(srv->thread, 5000);
    (void)CloseHandle(srv->thread);
#else
    (void)pthread_join(srv->thread, NULL);
#endif
    srv->started = false;
}

/*
 * ntu_send_all - 循环发送直到发完全部数据
 * 返回: 实际发送字节数（等于 len）或 -1（对端关闭/出错）。
 * 注意: 内层 recv/send 为阻塞调用，仅用于测试，不处理超时。
 */
static inline int ntu_send_all(intptr_t fd, const void *data, uint32_t len)
{
    const char *p = (const char *)data;
    uint32_t sent = 0U;

    while (sent < len) {
        int n = (int)send((ntu_fd_t)fd, p + sent, (int)(len - sent), 0);

        if (n <= 0) {
            return -1;
        }
        sent += (uint32_t)n;
    }
    return (int)sent;
}

/*
 * ntu_recv_some - 接收一次数据（可能不足 len）
 * 返回: 实际字节数；0 对端关闭；-1 错误。
 */
static inline int ntu_recv_some(intptr_t fd, void *data, uint32_t len)
{
    return (int)recv((ntu_fd_t)fd, (char *)data, (int)len, 0);
}

/*
 * ntu_recv_exact - 接收恰好 len 字节
 * 返回: len；对端提前关闭或出错返回 -1。
 * 说明: 循环调用 ntu_recv_some 补齐，适合读取固定长度报文。
 */
static inline int ntu_recv_exact(intptr_t fd, void *data, uint32_t len)
{
    uint8_t *p = (uint8_t *)data;
    uint32_t got = 0U;

    while (got < len) {
        int n = ntu_recv_some(fd, &p[got], len - got);

        if (n <= 0) {
            return -1;
        }
        got += (uint32_t)n;
    }
    return (int)got;
}

#endif /* ROS_PLATFORM_PC */

#endif /* NET_TEST_UTIL_H */
