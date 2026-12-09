/*
 * net_bsd.c - BSD socket 后端的原始接口（PC / lwIP）
 *
 * 提供 net_init / net_open / net_send / net_recv / net_close 与
 * net_dns_resolve / net_ping 中复用这些原语。
 * 非阻塞 connect + select 实现超时。
 *
 * 本文件仅在主机（或使用 lwIP 的目标）参与编译；
 * ML307 目标改用 src/modules/ml307/ml307_net.c 提供同样的原始接口。
 */

#include "net.h"
#include "net_cmd.h"
#include "ros.h"


#include <stdio.h>
#include <string.h>

/* 等待分片长度（毫秒）：分片等待并在片间让出 CPU */
#define NET_WAIT_SLICE_MS   5U


#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <icmpapi.h>
typedef SOCKET net_fd_t;
#define NET_INVALID_FD   INVALID_SOCKET
#define net_close_fd(fd) closesocket(fd)
#define NET_WOULD_BLOCK  WSAEWOULDBLOCK
#define NET_IN_PROGRESS  WSAEWOULDBLOCK
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#if defined(NET_USE_LWIP) || defined(ROS_USE_LWIP)
#include "lwip/sockets.h"
#include "lwip/netdb.h"
#else
#include <arpa/inet.h>
#include <netinet/ip.h>
#include <netinet/ip_icmp.h>
#include <netinet/tcp.h>
#include <signal.h>
#include <time.h>
#endif
typedef int net_fd_t;
#define NET_INVALID_FD   (-1)
#define net_close_fd(fd) close(fd)
#define NET_WOULD_BLOCK  EWOULDBLOCK
#define NET_IN_PROGRESS  EINPROGRESS
#endif

static int s_net_ref;

/* ---------------- 基础工具 ---------------- */

/*
 * net_set_nonblock - 设置/清除 socket 非阻塞模式
 * 参数 @on: true 设为非阻塞，false 恢复阻塞
 * 返回: NET_OK / NET_ERR_IO
 * 注意: 返回后 socket 的阻塞状态与请求一致，连接建立后本文件会主动恢复阻塞。
 */
static int net_set_nonblock(net_fd_t fd, bool on)
{
#if defined(_WIN32)
    u_long mode = on ? 1UL : 0UL;

    return (ioctlsocket(fd, FIONBIO, &mode) == 0) ? NET_OK : NET_ERR_IO;
#else
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0) {
        return NET_ERR_IO;
    }
    if (on) {
        flags |= O_NONBLOCK;
    } else {
        flags &= ~O_NONBLOCK;
    }
    return (fcntl(fd, F_SETFL, flags) == 0) ? NET_OK : NET_ERR_IO;
#endif
}

/*
 * net_last_error - 获取最近一次 socket 错误码
 * 返回: Windows 为 WSAGetLastError()，其余为 errno。
 * 说明: 屏蔽平台差异，供上层与 NET_WOULD_BLOCK / NET_IN_PROGRESS 比较。
 */
static int net_last_error(void)
{
#if defined(_WIN32)
    return WSAGetLastError();
#else
    return errno;
#endif
}

/*
 * 等待 fd 可读 / 可写，返回 1 就绪，0 超时，-1 错误。
 * 等待按 NET_WAIT_SLICE_MS 分片进行，每片之间让出 CPU：
 * PC 侧是单线程协作式调度，阻塞在 select() 里会让其它任务（例如同进程内的
 * Modbus 服务端任务）无法推进，客户端与服务端同进程时就会互相饿死。
 */
/*
 * net_wait - 分段等待 socket 可读或可写
 * 参数 @fd:        socket
 *      @for_write: true 等待可写，false 等待可读
 *      @timeout_ms: 总超时（毫秒）
 * 返回: 1 就绪，0 总超时，-1 错误
 * 说明: 按 NET_WAIT_SLICE_MS 切片轮询，片间 ros_sleep_ms(1) 让出 CPU。
 *       这样单线程协作式调度下，同进程内的服务端任务才不会被客户端的阻塞
 *       等待饿死（例如 Modbus 客户端与服务端同进程时）。
 */
static int net_wait(net_fd_t fd, bool for_write, uint32_t timeout_ms)
{
    uint32_t left = timeout_ms;
    int rc;

    for (;;) {
        fd_set set;
        struct timeval tv;
        uint32_t slice = (left > NET_WAIT_SLICE_MS) ? NET_WAIT_SLICE_MS : left;

        FD_ZERO(&set);
        FD_SET(fd, &set);
        tv.tv_sec = (long)(slice / 1000U);
        tv.tv_usec = (long)((slice % 1000U) * 1000U);
        rc = select((int)fd + 1, for_write ? NULL : &set,
                    for_write ? &set : NULL, NULL, &tv);
        if (rc > 0) {
            return 1;
        }
        if (rc < 0) {
            return -1;
        }
        if (left <= slice) {
            return 0;                     /* 总超时 */
        }
        left -= slice;
        ros_sleep_ms(1U);                 /* 让出 CPU 给其它任务 */
    }
}

/* ---------------- 生命周期 ---------------- */

/*
 * net_init - 网络栈初始化（引用计数）
 * 返回: NET_OK / NET_ERR_IO（Windows WSAStartup 失败）
 * 说明: 首次调用时完成平台初始化（Windows WSAStartup，POSIX 忽略 SIGPIPE）；
 *       可多次调用，需与 net_deinit 配对。
 */
int net_init(void)
{
    if (s_net_ref == 0) {
#if defined(_WIN32)
        WSADATA data;

        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) {
            return NET_ERR_IO;
        }
#elif !defined(NET_USE_LWIP) && !defined(ROS_USE_LWIP)
        (void)signal(SIGPIPE, SIG_IGN);
#endif
    }
    s_net_ref++;
    /* 命令注册统一在应用的 app_cmd.c（net_cmd_register） */
    return NET_OK;
}

/*
 * net_deinit - 网络栈反初始化（引用计数）
 * 返回: 恒为 NET_OK。
 * 说明: 计数归零时在 Windows 上调用 WSACleanup；计数不会减到负数。
 */
int net_deinit(void)
{
    if (s_net_ref > 0) {
        s_net_ref--;
#if defined(_WIN32)
        if (s_net_ref == 0) {
            (void)WSACleanup();
        }
#endif
    }
    return NET_OK;
}

/* ---------------- 原始接口 ---------------- */

/*
 * net_open - 建立 TCP/UDP 客户端连接
 * 参数 @sock:       输出 socket 句柄，成功后可被其它 net_* 使用
 *      @type:       NET_TCP 或 NET_UDP
 *      @host:       主机名或 IP（非空）
 *      @port:       端口
 *      @timeout_ms: 连接超时；0 使用 NET_DEFAULT_TIMEOUT
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_IO / NET_ERR_TIMEOUT
 * 说明: 先非阻塞 connect，未立即完成则用 net_wait 等待可写，再用 SO_ERROR
 *       判断真实连接结果；TCP 额外启用 TCP_NODELAY。成功前会按地址列表重试。
 * 注意: 成功后 socket 恢复阻塞模式；失败不返回半初始化句柄。
 */
int net_open(net_sock_t *sock, net_type_t type, const char *host,
             uint16_t port, uint32_t timeout_ms)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *p;
    char port_text[8];
    net_fd_t fd = NET_INVALID_FD;
    int rc = NET_ERR_IO;

    if (sock == NULL || host == NULL || host[0] == '\0') {
        return NET_ERR_PARAM;
    }
    memset(sock, 0, sizeof(*sock));
    sock->fd = (intptr_t)NET_INVALID_FD;
    if (net_init() != NET_OK) {
        return NET_ERR_IO;
    }
    if (timeout_ms == 0U) {
        timeout_ms = NET_DEFAULT_TIMEOUT;
    }

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = (type == NET_UDP) ? SOCK_DGRAM : SOCK_STREAM;
    str_printf(port_text, sizeof(port_text), "%u", (unsigned)port);
    if (getaddrinfo(host, port_text, &hints, &res) != 0) {
        return NET_ERR_IO;
    }

    for (p = res; p != NULL; p = p->ai_next) {
        fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd == NET_INVALID_FD) {
            continue;
        }
        if (type == NET_TCP) {
            int one = 1;

            (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
                             (const char *)&one, sizeof(one));
        }
        (void)net_set_nonblock(fd, true);
        if (connect(fd, p->ai_addr, (int)p->ai_addrlen) == 0) {
            rc = NET_OK;
        } else if (net_last_error() == NET_IN_PROGRESS ||
                   net_last_error() == NET_WOULD_BLOCK) {
            int ready = net_wait(fd, true, timeout_ms);

            if (ready == 1) {
                int err = 0;
                socklen_t elen = (socklen_t)sizeof(err);

                (void)getsockopt(fd, SOL_SOCKET, SO_ERROR,
                                 (char *)&err, &elen);
                rc = (err == 0) ? NET_OK : NET_ERR_IO;
            } else {
                rc = (ready == 0) ? NET_ERR_TIMEOUT : NET_ERR_IO;
            }
        }
        if (rc == NET_OK) {
            break;
        }
        (void)net_close_fd(fd);
        fd = NET_INVALID_FD;
    }
    freeaddrinfo(res);

    if (rc != NET_OK) {
        return rc;
    }
    (void)net_set_nonblock(fd, false);
    sock->fd = (intptr_t)fd;
    sock->type = (uint8_t)type;
    sock->used = true;
    return NET_OK;
}

/*
 * net_is_open - 判断 socket 是否处于有效打开状态
 * 返回: true 有效，false 无效（空指针/未使用/fd 非法）。
 */
bool net_is_open(const net_sock_t *sock)
{
    return (sock != NULL && sock->used &&
            (net_fd_t)sock->fd != NET_INVALID_FD);
}

/*
 * net_send - 发送完整数据块
 * 参数 @data/@len: 待发送缓冲区（len 为 0 时允许 data 为 NULL）
 * 返回: 实际发送字节数（等于 len）或 NET_ERR_PARAM / NET_ERR_TIMEOUT / NET_ERR_IO
 * 说明: 循环处理短写；遇到 WOULD_BLOCK 时等待可写，等待超时返回 TIMEOUT。
 * 注意: 返回值在 C 中是 int，len 超过 INT_MAX 会被截断。
 */
int net_send(net_sock_t *sock, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t sent = 0U;

    if (!net_is_open(sock) || (data == NULL && len != 0U)) {
        return NET_ERR_PARAM;
    }
    while (sent < len) {
        int n = (int)send((net_fd_t)sock->fd, (const char *)p + sent,
                          (int)(len - sent), 0);

        if (n > 0) {
            sent += (uint32_t)n;
            continue;
        }
        if (n < 0 && (net_last_error() == NET_WOULD_BLOCK)) {
            if (net_wait((net_fd_t)sock->fd, true, NET_DEFAULT_TIMEOUT) != 1) {
                return NET_ERR_TIMEOUT;
            }
            continue;
        }
        return NET_ERR_IO;
    }
    return (int)sent;
}

/*
 * net_recv - 在超时内接收一次数据
 * 参数 @timeout_ms: 等待可读的超时
 * 返回: >0 实际字节数；0 超时或 WOULD_BLOCK（暂无数据）；
 *       NET_ERR_CLOSED 对端关闭；NET_ERR_PARAM / NET_ERR_IO 错误
 * 注意: 0 同时表示“超时”和“暂时无数据”，调用者需结合业务判断。
 */
int net_recv(net_sock_t *sock, void *data, uint32_t len, uint32_t timeout_ms)
{
    int ready;
    int n;

    if (!net_is_open(sock) || data == NULL || len == 0U) {
        return NET_ERR_PARAM;
    }
    ready = net_wait((net_fd_t)sock->fd, false, timeout_ms);
    if (ready == 0) {
        return 0;
    }
    if (ready < 0) {
        return NET_ERR_IO;
    }
    n = (int)recv((net_fd_t)sock->fd, (char *)data, (int)len, 0);
    if (n > 0) {
        return n;
    }
    if (n == 0) {
        return NET_ERR_CLOSED;
    }
    if (net_last_error() == NET_WOULD_BLOCK) {
        return 0;
    }
    return NET_ERR_IO;
}

/*
 * net_close - 关闭 socket 并复位句柄
 * 返回: NET_OK / NET_ERR_PARAM（sock 为 NULL）
 * 说明: 已打开时关闭底层 fd；无论成功与否都置 fd 无效、used=false、user=NULL，
 *       避免句柄被重复关闭。
 */
int net_close(net_sock_t *sock)
{
    if (sock == NULL) {
        return NET_ERR_PARAM;
    }
    if (sock->used && (net_fd_t)sock->fd != NET_INVALID_FD) {
        (void)net_close_fd((net_fd_t)sock->fd);
    }
    sock->fd = (intptr_t)NET_INVALID_FD;
    sock->used = false;
    sock->user = NULL;
    return NET_OK;
}


/* ---------------- TCP 服务端 ---------------- */

/*
 * net_listen - 创建 TCP 监听 socket
 * 参数 @port:    监听端口（不能为 0）
 *      @backlog: 连接队列长度；0 使用默认 4
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_IO
 * 说明: 绑定 INADDR_ANY 并 listen，成功后设为非阻塞，便于 net_accept 轮询。
 * 注意: 监听 socket 的 type 固定为 NET_TCP。
 */
int net_listen(net_sock_t *sock, uint16_t port, uint32_t backlog)
{
    struct sockaddr_in addr;
    net_fd_t fd;
    int one = 1;

    if (sock == NULL || port == 0U) {
        return NET_ERR_PARAM;
    }
    memset(sock, 0, sizeof(*sock));
    sock->fd = (intptr_t)NET_INVALID_FD;
    if (net_init() != NET_OK) {
        return NET_ERR_IO;
    }

    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == NET_INVALID_FD) {
        return NET_ERR_IO;
    }
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR,
                     (const char *)&one, sizeof(one));

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 ||
        listen(fd, (int)((backlog != 0U) ? backlog : 4U)) != 0) {
        net_close_fd(fd);
        return NET_ERR_IO;
    }
    (void)net_set_nonblock(fd, true);

    sock->fd = (intptr_t)fd;
    sock->type = NET_TCP;
    sock->used = true;
    return NET_OK;
}

/*
 * net_accept - 接受一个 TCP 连接
 * 参数 @listen_sock: 已打开的监听 socket
 *      @client_sock: 输出客户端 socket（会被清零）
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_TIMEOUT（暂无连接）/ NET_ERR_IO
 * 说明: 监听 socket 为非阻塞，无连接时返回 TIMEOUT，调用者可稍后再试。
 */
int net_accept(net_sock_t *listen_sock, net_sock_t *client_sock)
{
    net_fd_t fd;

    if (listen_sock == NULL || client_sock == NULL ||
        !net_is_open(listen_sock)) {
        return NET_ERR_PARAM;
    }
    memset(client_sock, 0, sizeof(*client_sock));
    client_sock->fd = (intptr_t)NET_INVALID_FD;

    fd = accept((net_fd_t)listen_sock->fd, NULL, NULL);
    if (fd == NET_INVALID_FD) {
        return (net_last_error() == NET_WOULD_BLOCK) ? NET_ERR_TIMEOUT
                                                     : NET_ERR_IO;
    }
    client_sock->fd = (intptr_t)fd;
    client_sock->type = NET_TCP;
    client_sock->used = true;
    return NET_OK;
}

/*
 * net_select - 在多个 socket 上等待可读事件
 * 参数 @socks:    socket 指针数组
 *      @count:    数量，范围 (0, NET_SELECT_MAX]
 *      @timeout_ms: 总超时
 *      @readable: 输出数组，与 socks 一一对应
 * 返回: 就绪个数（>=0）或 NET_ERR_PARAM / NET_ERR_IO
 * 说明: 与 net_wait 一样按 NET_WAIT_SLICE_MS 切片，片间让出 CPU，避免饿死同进程
 *       的其它任务；无任何打开 socket 时直接返回 0。
 */
int net_select(net_sock_t *const *socks, uint32_t count, uint32_t timeout_ms,
               bool *readable)
{
    fd_set set;
    struct timeval tv;
    bool has_open = false;
    uint32_t i;
    uint32_t left = timeout_ms;
    int rc;
#if !defined(_WIN32)
    net_fd_t maxfd = 0;
#endif

    if (socks == NULL || readable == NULL || count == 0U ||
        count > NET_SELECT_MAX) {
        return NET_ERR_PARAM;
    }

    for (i = 0U; i < count; i++) {
        readable[i] = false;
    }

    /*
     * 分片等待：每片之间让出 CPU，协作式调度下其它任务才能推进
     * （否则同进程内的服务端任务会被客户端的阻塞读饿死）。
     */
    for (;;) {
        uint32_t slice = (left > NET_WAIT_SLICE_MS) ? NET_WAIT_SLICE_MS : left;

        FD_ZERO(&set);
        has_open = false;
#if !defined(_WIN32)
        maxfd = 0;
#endif
        for (i = 0U; i < count; i++) {
            if (!net_is_open(socks[i])) {
                continue;
            }
            FD_SET((net_fd_t)socks[i]->fd, &set);
#if !defined(_WIN32)
            if (!has_open || (net_fd_t)socks[i]->fd > maxfd) {
                maxfd = (net_fd_t)socks[i]->fd;
            }
#endif
            has_open = true;
        }
        if (!has_open) {
            return 0;
        }

        tv.tv_sec = (long)(slice / 1000U);
        tv.tv_usec = (long)((slice % 1000U) * 1000U);
#if defined(_WIN32)
        rc = select(0, &set, NULL, NULL, &tv);
#else
        rc = select((int)maxfd + 1, &set, NULL, NULL, &tv);
#endif
        if (rc < 0) {
            return NET_ERR_IO;
        }
        if (rc > 0) {
            for (i = 0U; i < count; i++) {
                if (net_is_open(socks[i]) &&
                    FD_ISSET((net_fd_t)socks[i]->fd, &set)) {
                    readable[i] = true;
                }
            }
            return rc;
        }
        if (left <= slice) {
            return 0;                     /* 总超时 */
        }
        left -= slice;
        ros_sleep_ms(1U);                 /* 让出 CPU 给其它任务 */
    }
}


/* ---------------- DNS ---------------- */


/*
 * net_dns_resolve - 解析主机名为 IPv4 点分十进制字符串
 * 参数 @host: 主机名或 IP 字面量
 *      @ip:   输出缓冲区
 *      @size: 缓冲区容量
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_IO
 * 说明: 只取 AF_INET 结果；使用 inet_ntoa，非线程安全（结果指向静态缓冲，
 *       但这里立即拷贝到 ip）。
 */
int net_dns_resolve(const char *host, char *ip, uint32_t size)
{
    struct addrinfo hints;
    struct addrinfo *res = NULL;
    struct addrinfo *p;
    int rc = NET_ERR_IO;

    if (host == NULL || host[0] == '\0' || ip == NULL || size == 0U) {
        return NET_ERR_PARAM;
    }
    if (net_init() != NET_OK) {
        return NET_ERR_IO;
    }

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(host, NULL, &hints, &res) != 0) {
        return NET_ERR_IO;
    }
    for (p = res; p != NULL; p = p->ai_next) {
        const struct sockaddr_in *sin =
            (const struct sockaddr_in *)p->ai_addr;
        const char *text = inet_ntoa(sin->sin_addr);

        if (text != NULL) {
            (void)str_printf(ip, size, "%s", text);
            rc = NET_OK;
            break;
        }
    }
    freeaddrinfo(res);
    return rc;
}


/* ---------------- ping ---------------- */


#define NET_PING_DEFAULT_MS   1000U

#if defined(_WIN32) || (!defined(NET_USE_LWIP) && !defined(ROS_USE_LWIP))

/*
 * net_delay_ms - 毫秒级延时
 * 说明: Windows 用 Sleep，POSIX 用 nanosleep；不可用于 ISR 或需要高精度定时的场景。
 */
static void net_delay_ms(uint32_t ms)
{
#if defined(_WIN32)
    Sleep((DWORD)ms);
#else
    struct timespec ts;

    ts.tv_sec = (time_t)(ms / 1000U);
    ts.tv_nsec = (long)((ms % 1000U) * 1000000U);
    (void)nanosleep(&ts, NULL);
#endif
}

/*
 * net_ping_once - 发送一次 ICMP Echo（Windows 实现，使用 IcmpSendEcho）
 * 参数 @ip:         目标 IPv4 文本
 *      @seq:        序列号，同时用于生成 payload 填充
 *      @timeout_ms: 单包超时
 *      @rtt_ms:     输出往返时延（毫秒）
 * 返回: 0 成功，-1 失败/超时/地址非法
 * 注意: IcmpSendEcho 需要管理员权限；payload 用 0x5A^seq 填充便于区分。
 */
#if defined(_WIN32)

static int net_ping_once(const char *ip, uint32_t seq, uint32_t timeout_ms,
                         uint32_t *rtt_ms)
{
    HANDLE handle;
    IPAddr addr;
    uint8_t payload[32];
    uint8_t reply_buf[sizeof(ICMP_ECHO_REPLY) + sizeof(payload) + 8U];
    ICMP_ECHO_REPLY *reply = (ICMP_ECHO_REPLY *)reply_buf;
    DWORD n;

    handle = IcmpCreateFile();
    if (handle == INVALID_HANDLE_VALUE) {
        return -1;
    }
    addr = inet_addr(ip);
    if (addr == INADDR_NONE) {
        IcmpCloseHandle(handle);
        return -1;
    }
    memset(payload, (int)(0x5A ^ (uint8_t)seq), sizeof(payload));
    memset(reply_buf, 0, sizeof(reply_buf));
    n = IcmpSendEcho(handle, addr, payload, (WORD)sizeof(payload), NULL,
                     reply_buf, (DWORD)sizeof(reply_buf), (DWORD)timeout_ms);
    if (n > 0 && reply->Status == IP_SUCCESS) {
        *rtt_ms = reply->RoundTripTime;
        IcmpCloseHandle(handle);
        return 0;
    }
    IcmpCloseHandle(handle);
    return -1;
}

#else /* !_WIN32 */

/*
 * net_now_ms - 读取单调时钟毫秒数
 * 返回: 自任意起点以来的毫秒数，仅用于计算时间差。
 * 说明: 使用 CLOCK_MONOTONIC，避免系统时间跳变影响 RTT 统计。
 */
static uint64_t net_now_ms(void)
{
    struct timespec ts;

    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000U + (uint64_t)(ts.tv_nsec / 1000000L);
}

/*
 * net_icmp_sum - 计算 ICMP 头校验和
 * 参数 @data: 待校验数据（调用前 checksum 字段应为 0）
 *      @len:  字节数
 * 返回: 16 位反码和
 * 说明: 按主机字节序累加 16 位字，奇数长度时补一个字节，最后折叠进位取反。
 */
static uint16_t net_icmp_sum(const void *data, uint32_t len)
{
    const uint16_t *p = (const uint16_t *)data;
    uint32_t sum = 0U;

    while (len > 1U) {
        sum += *p++;
        len -= 2U;
    }
    if (len != 0U) {
        sum += *(const uint8_t *)p;
    }
    while ((sum >> 16) != 0U) {
        sum = (sum & 0xFFFFU) + (sum >> 16);
    }
    return (uint16_t)(~sum);
}

/*
 * net_ping_once - 发送一次 ICMP Echo（POSIX 实现）
 * 参数 @ip:         目标 IPv4 文本
 *      @seq:        序列号，用于匹配回包
 *      @timeout_ms: 单包总超时
 *      @rtt_ms:     输出往返时延（毫秒）
 * 返回: 0 成功，-1 失败/超时/地址非法
 * 说明: 先尝试无特权 ICMP socket（SOCK_DGRAM），失败再退回 SOCK_RAW（通常需 root）。
 *       raw 模式下回包带 IP 头，需按 ihl 跳过；用 ident+seq 过滤非本进程回包。
 */
static int net_ping_once(const char *ip, uint32_t seq, uint32_t timeout_ms,
                         uint32_t *rtt_ms)
{
    struct sockaddr_in dst;
    struct icmphdr req;
    uint16_t ident = (uint16_t)((getpid() ^ (int)seq) & 0xFFFF);
    uint64_t start;
    int fd;
    bool raw = false;

    fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_ICMP);
    if (fd < 0) {
        fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        raw = true;
    }
    if (fd < 0) {
        return -1;
    }
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = inet_addr(ip);
    if (dst.sin_addr.s_addr == INADDR_NONE) {
        (void)close(fd);
        return -1;
    }

    memset(&req, 0, sizeof(req));
    req.type = ICMP_ECHO;
    req.code = 0;
    req.un.echo.id = htons(ident);
    req.un.echo.sequence = htons((uint16_t)seq);
    req.checksum = net_icmp_sum(&req, sizeof(req));

    start = net_now_ms();
    if (sendto(fd, &req, sizeof(req), 0, (struct sockaddr *)&dst,
               sizeof(dst)) < 1) {
        (void)close(fd);
        return -1;
    }

    for (;;) {
        uint8_t buf[256];
        struct icmphdr *rep = (struct icmphdr *)buf;
        uint64_t elapsed = net_now_ms() - start;
        uint32_t remain = (elapsed < timeout_ms)
                          ? (uint32_t)(timeout_ms - elapsed) : 0U;
        struct timeval tv;
        fd_set rfds;
        ssize_t n;

        if (remain == 0U) {
            break;
        }
        FD_ZERO(&rfds);
        FD_SET(fd, &rfds);
        tv.tv_sec = (long)(remain / 1000U);
        tv.tv_usec = (long)((remain % 1000U) * 1000U);
        if (select(fd + 1, &rfds, NULL, NULL, &tv) <= 0) {
            break;
        }
        n = recvfrom(fd, buf, sizeof(buf), 0, NULL, NULL);
        if (n <= 0) {
            break;
        }
        if (raw) {
            const struct iphdr *iph = (const struct iphdr *)buf;
            uint32_t hlen = (uint32_t)iph->ihl * 4U;

            if (n < (ssize_t)(hlen + sizeof(struct icmphdr))) {
                continue;
            }
            rep = (struct icmphdr *)(buf + hlen);
            if (ntohs(rep->un.echo.id) != ident) {
                continue;
            }
        }
        if (rep->type != ICMP_ECHOREPLY ||
            ntohs(rep->un.echo.sequence) != (uint16_t)seq) {
            continue;
        }
        *rtt_ms = (uint32_t)(net_now_ms() - start);
        (void)close(fd);
        return 0;
    }
    (void)close(fd);
    return -1;
}

#endif /* _WIN32 */

/*
 * net_ping - 连续 ICMP 探测并统计（有 ICMP 实现的平台）
 * 参数 @host:        目标主机名或 IP
 *      @count:       发送包数（>0）
 *      @interval_ms: 包间隔；0 使用 NET_PING_DEFAULT_MS
 *      @timeout_ms:  单包超时；0 使用 NET_PING_DEFAULT_MS
 *      @cb:          每包回调（可为 NULL）
 *      @user:        回调透传参数
 *      @stat:        输出统计（可为 NULL）
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_IO（域名解析失败）
 * 注意: 超时参数与间隔共用默认值；平均 RTT 仅在收到包时计算，避免除零。
 */
int net_ping(const char *host, uint32_t count, uint32_t interval_ms,
             uint32_t timeout_ms, net_ping_cb cb, void *user,
             net_ping_stat_t *stat)
{
    char ip[32];
    uint32_t received = 0U;
    uint32_t min_ms = 0U;
    uint32_t max_ms = 0U;
    uint32_t sum_ms = 0U;
    uint32_t i;

    if (host == NULL || host[0] == '\0' || count == 0U) {
        return NET_ERR_PARAM;
    }
    if (interval_ms == 0U) {
        interval_ms = NET_PING_DEFAULT_MS;
    }
    if (timeout_ms == 0U) {
        timeout_ms = NET_PING_DEFAULT_MS;
    }
    if (net_dns_resolve(host, ip, sizeof(ip)) != NET_OK) {
        return NET_ERR_IO;
    }

    for (i = 1U; i <= count; i++) {
        uint32_t rtt = 0U;
        bool ok = (net_ping_once(ip, i, timeout_ms, &rtt) == 0);

        if (ok) {
            received++;
            sum_ms += rtt;
            if (received == 1U || rtt < min_ms) {
                min_ms = rtt;
            }
            if (rtt > max_ms) {
                max_ms = rtt;
            }
        }
        if (cb != NULL) {
            cb(i, rtt, ok, user);
        }
        if (i < count) {
            net_delay_ms(interval_ms);
        }
    }
    if (stat != NULL) {
        stat->sent = count;
        stat->received = received;
        stat->min_ms = min_ms;
        stat->max_ms = max_ms;
        stat->avg_ms = (received != 0U) ? (sum_ms / received) : 0U;
    }
    return NET_OK;
}

#else /* lwIP：无 ICMP socket */

/*
 * net_ping - lwIP 平台桩实现
 * 返回: 恒为 NET_ERR_NOT_SUPPORTED（lwIP 通常未启用 ICMP socket）。
 * 说明: 所有参数被显式忽略，保持与有 ICMP 实现平台相同的函数签名。
 */
int net_ping(const char *host, uint32_t count, uint32_t interval_ms,
             uint32_t timeout_ms, net_ping_cb cb, void *user,
             net_ping_stat_t *stat)
{
    (void)host;
    (void)count;
    (void)interval_ms;
    (void)timeout_ms;
    (void)cb;
    (void)user;
    (void)stat;
    return NET_ERR_NOT_SUPPORTED;
}

#endif /* 有 ICMP 实现 */


