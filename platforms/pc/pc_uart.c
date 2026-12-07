/*
 * PC 平台 UART 模拟实现。
 *
 * 实例映射（config.id 为 0 基编号，由 hal_uart_init 转换为内部编码）：
 *   - instance 0（内部编码 1）：UART0，默认映射 stdin/stdout（shell 控制台）；
 *     定义 PC_UART1_TCP=1 时改为 TCP 127.0.0.1:65501；
 *   - instance 1..5（内部编码 2..6）：UART1..UART5，TCP 模拟串口，
 *     端口分别为 65501..65505；
 *   - 若 base.instance 为 NULL（测试注入等场景）：自动分配一个空闲虚拟串口。
 *
 * TCP 串口为客户端模式（连接本机端口），非阻塞连接/收发；
 * 对端未就绪时按 PC_UART_TCP_RETRY_MS 周期重连，不阻塞协作式调度器。
 *
 * 测试注入接口 ros_pc_uart_inject()/ros_pc_uart_get_tx() 仍使用内存缓冲，
 * 与 TCP 收发共用同一 rx/tx 缓冲语义。
 */

#include "pc.h"
#include "ros.h"

#include <stdio.h>
#include <string.h>

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <conio.h>
#else
#include <unistd.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <errno.h>
#endif

/* UART0 传输选择：0 = stdin/stdout（默认，作为 shell 控制台）；
 * 1 = TCP 127.0.0.1:65501。可在此修改，或用 -DPC_UART1_TCP=1 覆盖。 */
#ifndef PC_UART1_TCP
#define PC_UART1_TCP        0
#endif
/* UART1..UART5 固定映射到 65501..65505（65501 + uart_id - 1） */
#define PC_UART_TCP_PORT_BASE   65501U
#define PC_UART_TCP_RETRY_MS    1000U
/* 发送时等待建链的上限：避免启动阶段第一帧因 connect 未完成被丢弃 */
#define PC_UART_TCP_CONNECT_WAIT_MS 200U

#define PC_UART_MAX        8
#define PC_UART_BUF_SIZE   4096U

#if defined(_WIN32)
typedef SOCKET pc_sock_t;
#define PC_SOCK_INVALID    INVALID_SOCKET
#else
typedef int pc_sock_t;
#define PC_SOCK_INVALID    (-1)
#endif

typedef struct {
    bool used;
    bool stdio;                 /* true: UART1，映射到 stdin/stdout */
    bool tcp;                   /* true: TCP 模拟串口 */
    bool connected;             /* TCP 已连接 */
    bool connecting;            /* TCP 连接中（非阻塞 connect 未完成） */
    bool tried;                 /* 是否已发起过连接（避免 tick=0 时被重试周期拦住） */
    uint8_t port_index;         /* 0 = UART1 → 65501, 1 = UART2 → 65502 ... */
    uint32_t last_try;          /* 上次发起连接的时刻（ms） */
    pc_sock_t sock;             /* PC_SOCK_INVALID 表示未建立 */
    const void *owner;
    uint8_t tx[PC_UART_BUF_SIZE];
    size_t tx_len;
    uint8_t rx[PC_UART_BUF_SIZE];
    size_t rx_len;
} pc_uart_ctx_t;

static pc_uart_ctx_t s_uart[PC_UART_MAX];   /* UART2..N */
static pc_uart_ctx_t s_uart1;               /* UART1（标准控制台） */

/*
 * base.instance 编码：
 *   NULL   未分配
 *   (void*)1            UART1
 *   (void*)(index + 2)  UART2 + index
 */
static pc_uart_ctx_t *pc_uart_lookup(hal_uart_t *handle)
{
    uintptr_t instance;

    if (handle == NULL) {
        return NULL;
    }
    instance = (uintptr_t)handle->base.instance;
    if (instance == 1U) {
        return (s_uart1.used && s_uart1.owner == handle) ? &s_uart1 : NULL;
    }
    if (instance >= 2U) {
        uintptr_t index = instance - 2U;

        if (index < PC_UART_MAX && s_uart[index].used &&
            s_uart[index].owner == handle) {
            return &s_uart[index];
        }
    }
    return NULL;
}

static pc_uart_ctx_t *pc_uart_alloc(hal_uart_t *handle)
{
    uintptr_t instance;
    int index;

    if (handle == NULL) {
        return NULL;
    }

    /* 已分配过则直接复用 */
    {
        pc_uart_ctx_t *ctx = pc_uart_lookup(handle);
        if (ctx != NULL) {
            return ctx;
        }
    }

    instance = (uintptr_t)handle->base.instance;
    if (instance == 1U) {
        if (s_uart1.used && s_uart1.owner != handle) {
            return NULL;
        }
        if (!s_uart1.used) {
            memset(&s_uart1, 0, sizeof(s_uart1));
            s_uart1.used = true;
            s_uart1.owner = handle;
            s_uart1.stdio = (PC_UART1_TCP == 0);
            s_uart1.tcp = (PC_UART1_TCP != 0);
            s_uart1.port_index = 0U;
            s_uart1.sock = PC_SOCK_INVALID;
        }
        return &s_uart1;
    }

    if (instance >= 2U) {
        index = (int)(instance - 2U);
        if (index >= PC_UART_MAX) {
            return NULL;
        }
        if (s_uart[index].used && s_uart[index].owner != handle) {
            return NULL;
        }
        if (!s_uart[index].used) {
            memset(&s_uart[index], 0, sizeof(s_uart[index]));
            s_uart[index].used = true;
            s_uart[index].owner = handle;
            s_uart[index].tcp = true;
            s_uart[index].port_index = (uint8_t)index;
            s_uart[index].sock = PC_SOCK_INVALID;
        }
        return &s_uart[index];
    }

    /* instance == NULL：自动分配第一个空闲虚拟串口 */
    for (index = 0; index < PC_UART_MAX; index++) {
        if (!s_uart[index].used) {
            memset(&s_uart[index], 0, sizeof(s_uart[index]));
            s_uart[index].used = true;
            s_uart[index].owner = handle;
            s_uart[index].tcp = true;
            s_uart[index].port_index = (uint8_t)index;
            s_uart[index].sock = PC_SOCK_INVALID;
            handle->base.instance = (void *)(uintptr_t)(index + 2);
            return &s_uart[index];
        }
    }
    return NULL;
}

static void pc_uart_emit_tx(hal_uart_t *handle, size_t length)
{
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_UART_EVENT_TX_COMPLETE, length, handle->user_data);
    }
}

static size_t pc_uart_append_tx(pc_uart_ctx_t *ctx, const uint8_t *data, size_t length)
{
    size_t space = PC_UART_BUF_SIZE - ctx->tx_len;
    size_t n = HAL_MIN(length, space);

    if (n > 0U) {
        memcpy(&ctx->tx[ctx->tx_len], data, n);
        ctx->tx_len += n;
    }
    return n;
}

/* ============================== TCP 模拟串口 ============================== */

static bool pc_sock_ready(void)
{
#if defined(_WIN32)
    static bool ready;

    if (!ready) {
        WSADATA d;

        if (WSAStartup(MAKEWORD(2, 2), &d) == 0) {
            ready = true;
        }
    }
    return ready;
#else
    return true;
#endif
}

static bool pc_sock_would_block(void)
{
#if defined(_WIN32)
    return (WSAGetLastError() == WSAEWOULDBLOCK);
#else
    return (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
}

static bool pc_sock_in_progress(void)
{
#if defined(_WIN32)
    int e = WSAGetLastError();
    return (e == WSAEWOULDBLOCK || e == WSAEINPROGRESS ||
            e == WSAEALREADY || e == WSAEINVAL);
#else
    return (errno == EINPROGRESS || errno == EALREADY ||
            errno == EWOULDBLOCK || errno == EAGAIN);
#endif
}

static void pc_sock_close(pc_sock_t s)
{
#if defined(_WIN32)
    (void)closesocket(s);
#else
    (void)close(s);
#endif
}

static void pc_sock_set_nonblock(pc_sock_t s)
{
#if defined(_WIN32)
    u_long mode = 1U;

    (void)ioctlsocket(s, FIONBIO, &mode);
#else
    int fl = fcntl(s, F_GETFL, 0);

    (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

/* 非阻塞 select 判断套接字是否可写（用于 connect 完成检测） */
static bool pc_sock_writable(pc_sock_t s)
{
    fd_set wfds;
    struct timeval tv;

    FD_ZERO(&wfds);
    FD_SET(s, &wfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
#if defined(_WIN32)
    return (select(0, NULL, &wfds, NULL, &tv) > 0);
#else
    return (select((int)s + 1, NULL, &wfds, NULL, &tv) > 0);
#endif
}

static void pc_uart_tcp_disconnect(pc_uart_ctx_t *ctx)
{
    if (ctx->sock != PC_SOCK_INVALID) {
        pc_sock_close(ctx->sock);
    }
    ctx->sock = PC_SOCK_INVALID;
    ctx->connected = false;
    ctx->connecting = false;
}

/* 发起一次非阻塞连接（按重试周期节流） */
static void pc_uart_tcp_start(pc_uart_ctx_t *ctx)
{
    struct sockaddr_in addr;
    pc_sock_t s;
    int rc;
    uint32_t now = ros_tick_get();

    if (ctx->tried && (uint32_t)(now - ctx->last_try) < PC_UART_TCP_RETRY_MS) {
        return;
    }
    ctx->tried = true;
    ctx->last_try = now;

    if (!pc_sock_ready()) {
        return;
    }
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == PC_SOCK_INVALID) {
        return;
    }
    pc_sock_set_nonblock(s);

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)(PC_UART_TCP_PORT_BASE + ctx->port_index));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    rc = connect(s, (struct sockaddr *)&addr, (int)sizeof(addr));
    if (rc == 0) {
        ctx->sock = s;
        ctx->connected = true;
        ctx->connecting = false;
        return;
    }
    if (pc_sock_in_progress()) {
        ctx->sock = s;
        ctx->connecting = true;
        return;
    }
    pc_sock_close(s);
}

/* 检查非阻塞 connect 是否完成 */
static void pc_uart_tcp_finish(pc_uart_ctx_t *ctx)
{
    int err = 0;
#if defined(_WIN32)
    int len = (int)sizeof(err);
#else
    socklen_t len = (socklen_t)sizeof(err);
#endif

    if (!pc_sock_writable(ctx->sock)) {
        return;
    }
    if (getsockopt(ctx->sock, SOL_SOCKET, SO_ERROR, (char *)&err, &len) != 0) {
        err = -1;
    }
    if (err == 0) {
        ctx->connected = true;
        ctx->connecting = false;
    } else {
        pc_uart_tcp_disconnect(ctx);
    }
}

/* 驱动 TCP 串口：建链 + 收取数据到 rx 缓冲 */
static void pc_uart_poll_tcp(pc_uart_ctx_t *ctx)
{
    if (!ctx->connected) {
        if (ctx->connecting) {
            pc_uart_tcp_finish(ctx);
        }
        if (!ctx->connected) {
            pc_uart_tcp_start(ctx);
        }
        if (!ctx->connected) {
            return;
        }
    }

    while (ctx->rx_len < PC_UART_BUF_SIZE) {
        int n = recv(ctx->sock, (char *)&ctx->rx[ctx->rx_len],
                     (int)(PC_UART_BUF_SIZE - ctx->rx_len), 0);

        if (n > 0) {
            ctx->rx_len += (size_t)n;
            continue;
        }
        if (n == 0) {
            pc_uart_tcp_disconnect(ctx);        /* 对端关闭 */
            break;
        }
        if (pc_sock_would_block()) {
            break;
        }
        pc_uart_tcp_disconnect(ctx);
        break;
    }
}

/* TCP 发送：非阻塞尽量写完，拥塞时丢弃剩余字节 */
static void pc_uart_write_tcp(pc_uart_ctx_t *ctx, const uint8_t *data,
                              size_t length)
{
    size_t off = 0U;

    /* 首次发送时连接可能仍在建立：短暂等待，避免第一帧被丢弃 */
    if (!ctx->connected) {
        uint32_t start = ros_tick_get();

        while (!ctx->connected) {
            pc_uart_poll_tcp(ctx);
            if (ctx->connected) {
                break;
            }
            if ((uint32_t)(ros_tick_get() - start) >= PC_UART_TCP_CONNECT_WAIT_MS) {
                break;
            }
            ros_sleep_ms(1U);
        }
    }

    while (ctx->connected && off < length) {
        int n = send(ctx->sock, (const char *)data + off,
                     (int)(length - off), 0);

        if (n > 0) {
            off += (size_t)n;
            continue;
        }
        if (n == 0) {
            pc_uart_tcp_disconnect(ctx);
            break;
        }
        if (pc_sock_would_block()) {
            break;
        }
        pc_uart_tcp_disconnect(ctx);
        break;
    }
}

static void pc_uart_write_stdio(pc_uart_ctx_t *ctx, const uint8_t *data,
                                size_t length)
{
    if (ctx->stdio && length > 0U && data != NULL) {
        fwrite(data, 1U, length, stdout);
        fflush(stdout);
    }
}

static size_t pc_uart_consume_rx(pc_uart_ctx_t *ctx, uint8_t *data, size_t length)
{
    size_t n = HAL_MIN(length, ctx->rx_len);

    if (n > 0U) {
        memcpy(data, ctx->rx, n);
        if (n < ctx->rx_len) {
            memmove(ctx->rx, &ctx->rx[n], ctx->rx_len - n);
        }
        ctx->rx_len -= n;
    }
    return n;
}

/* UART1：把标准输入的非阻塞数据搬进接收缓冲，并回显可见字符 */
static void pc_uart_poll_stdio(pc_uart_ctx_t *ctx)
{
    if (ctx == NULL || !ctx->stdio) {
        return;
    }
#if defined(_WIN32)
    while (_kbhit() && ctx->rx_len < PC_UART_BUF_SIZE) {
        int ch = _getch();

        if (ch == 0 || ch == 224) {         /* 功能键/方向键：吞掉后续字节 */
            (void)_getch();
            continue;
        }
        if (ch == '\r') {                   /* Enter -> 换行 */
            fputs("\r\n", stdout);
            fflush(stdout);
            ctx->rx[ctx->rx_len++] = '\n';
        } else if (ch == '\b') {            /* 退格：擦除并交给 Shell 处理 */
            fputs("\b \b", stdout);
            fflush(stdout);
            ctx->rx[ctx->rx_len++] = '\b';
        } else {
            if (ch >= 32 && ch < 127) {
                fputc(ch, stdout);
                fflush(stdout);
            }
            ctx->rx[ctx->rx_len++] = (char)ch;
        }
    }
#else
    {
        fd_set rfds;
        struct timeval tv;

        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        tv.tv_sec = 0;
        tv.tv_usec = 0;
        if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0 &&
            FD_ISSET(STDIN_FILENO, &rfds)) {
            uint8_t tmp[64];
            ssize_t r = read(STDIN_FILENO, tmp, sizeof(tmp));
            size_t i;

            for (i = 0U; i < (size_t)r && ctx->rx_len < PC_UART_BUF_SIZE; i++) {
                ctx->rx[ctx->rx_len++] = tmp[i];
            }
        }
    }
#endif
}

/* 驱动当前串口：stdio 或 TCP */
static void pc_uart_poll(pc_uart_ctx_t *ctx)
{
    if (ctx == NULL) {
        return;
    }
    if (ctx->stdio) {
        pc_uart_poll_stdio(ctx);
    } else if (ctx->tcp) {
        pc_uart_poll_tcp(ctx);
    }
}

/* 串口发送：stdio 或 TCP */
static void pc_uart_write(pc_uart_ctx_t *ctx, const uint8_t *data, size_t length)
{
    if (ctx->stdio) {
        pc_uart_write_stdio(ctx, data, length);
    } else if (ctx->tcp) {
        pc_uart_write_tcp(ctx, data, length);
    }
}

int hal_uart_init(hal_uart_t *handle, const hal_uart_config_t *config)
{
    pc_uart_ctx_t *ctx;
    uintptr_t instance;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    instance = (uintptr_t)config->id + 1U;   /* 0 -> UART1 */
    if (instance > (uintptr_t)(PC_UART_MAX + 1)) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = (void *)instance;
    ctx = pc_uart_alloc(handle);
    if (ctx == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;

    /* TCP 模拟串口：初始化时立即发起一次连接（非阻塞，失败按周期重试） */
    if (ctx->tcp) {
        pc_uart_poll_tcp(ctx);
    }
    return HAL_OK;
}

int hal_uart_deinit(hal_uart_t *handle)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx != NULL) {
        pc_uart_tcp_disconnect(ctx);
        ctx->used = false;
        ctx->stdio = false;
        ctx->tcp = false;
        ctx->owner = NULL;
        ctx->tx_len = 0U;
        ctx->rx_len = 0U;
    }
    handle->base.instance = NULL;
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

int hal_uart_transmit(hal_uart_t *handle, const uint8_t *data,
                                 size_t length, uint32_t timeout)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    pc_uart_append_tx(ctx, data, length);
    pc_uart_write(ctx, data, length);
    pc_uart_emit_tx(handle, length);
    return HAL_OK;
}

int hal_uart_receive(hal_uart_t *handle, uint8_t *data,
                                size_t length, uint32_t timeout)
{
    pc_uart_ctx_t *ctx;
    size_t n;
    uint32_t start;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return 0;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }

    /* 等到首字节（timeout），之后只取已就绪数据即返回 */
    start = ros_tick_get();
    for (;;) {
        pc_uart_poll(ctx);
        if (ctx->rx_len > 0U) {
            break;
        }
        if (timeout == HAL_TIMEOUT_NONE) {
            return 0;
        }
        if (timeout != HAL_TIMEOUT_FOREVER &&
            (uint32_t)(ros_tick_get() - start) >= timeout) {
            return 0;
        }
        ros_sleep_ms(1U);
    }
    n = pc_uart_consume_rx(ctx, data, length);
    return (int)n;
}

int hal_uart_transmit_it(hal_uart_t *handle, const uint8_t *data,
                                    size_t length)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    pc_uart_append_tx(ctx, data, length);
    pc_uart_write(ctx, data, length);
    pc_uart_emit_tx(handle, length);
    return HAL_OK;
}

int hal_uart_receive_it(hal_uart_t *handle, uint8_t *data,
                                   size_t length)
{
    pc_uart_ctx_t *ctx;
    size_t n;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return HAL_TIMEOUT;
    }
    pc_uart_poll(ctx);
    if (ctx->rx_len == 0U) {
        return HAL_TIMEOUT;
    }
    n = pc_uart_consume_rx(ctx, data, length);
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_UART_EVENT_RX_COMPLETE, n, handle->user_data);
    }
    return HAL_OK;
}

int hal_uart_transmit_dma(hal_uart_t *handle, const uint8_t *data,
                                     size_t length)
{
    return hal_uart_transmit_it(handle, data, length);
}

int hal_uart_receive_dma(hal_uart_t *handle, uint8_t *data,
                                    size_t length)
{
    return hal_uart_receive_it(handle, data, length);
}

int hal_uart_receive_to_idle(hal_uart_t *handle, uint8_t *data,
                                        size_t length, hal_transfer_mode_e mode)
{
    pc_uart_ctx_t *ctx;
    size_t n;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(mode);
    if (length == 0U) {
        return HAL_OK;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return HAL_TIMEOUT;
    }
    pc_uart_poll(ctx);
    if (ctx->rx_len == 0U) {
        return HAL_TIMEOUT;
    }
    n = pc_uart_consume_rx(ctx, data, length);
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_UART_EVENT_RX_IDLE, n, handle->user_data);
    }
    return HAL_OK;
}

size_t hal_uart_get_rx_count(hal_uart_t *handle)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL) {
        return 0U;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx == NULL) {
        return 0U;
    }
    pc_uart_poll(ctx);
    return ctx->rx_len;
}

int hal_uart_abort_tx(hal_uart_t *handle)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx != NULL) {
        ctx->tx_len = 0U;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

int hal_uart_abort_rx(hal_uart_t *handle)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx != NULL) {
        ctx->rx_len = 0U;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

int hal_uart_abort(hal_uart_t *handle)
{
    pc_uart_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_uart_lookup(handle);
    if (ctx != NULL) {
        ctx->tx_len = 0U;
        ctx->rx_len = 0U;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

hal_state_e hal_uart_get_state(hal_uart_t *handle)
{
    if (handle == NULL) {
        return HAL_STATE_RESET;
    }
    return handle->base.state;
}

int hal_uart_get_error(hal_uart_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return handle->base.error;
}

int hal_uart_register_callback(hal_uart_t *handle,
                                          hal_uart_callback_t callback, void *user_data)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->callback = callback;
    handle->user_data = user_data;
    return HAL_OK;
}

/* ============================== 测试辅助 ============================== */

uint32_t ros_pc_uart_get_tx(hal_uart_t *h, uint8_t *buf, uint32_t cap)
{
    pc_uart_ctx_t *ctx;
    uint32_t n;

    if (h == NULL || buf == NULL) {
        return 0U;
    }
    ctx = pc_uart_lookup(h);
    if (ctx == NULL) {
        return 0U;
    }
    n = (uint32_t)HAL_MIN((size_t)cap, ctx->tx_len);
    if (n > 0U) {
        memcpy(buf, ctx->tx, n);
    }
    return n;
}

uint32_t ros_pc_uart_inject(hal_uart_t *h, const uint8_t *data, uint32_t len)
{
    pc_uart_ctx_t *ctx;
    size_t space;
    size_t n;

    if (h == NULL || (data == NULL && len > 0U)) {
        return 0U;
    }
    ctx = pc_uart_lookup(h);
    if (ctx == NULL) {
        ctx = pc_uart_alloc(h);
    }
    if (ctx == NULL) {
        return 0U;
    }
    space = PC_UART_BUF_SIZE - ctx->rx_len;
    n = HAL_MIN((size_t)len, space);
    if (n > 0U) {
        memcpy(&ctx->rx[ctx->rx_len], data, n);
        ctx->rx_len += n;
    }
    return (uint32_t)n;
}

/* 由 ros_pc_reset_state() 调用，复位 UART1 与全部虚拟串口 */
void pc_uart_reset(void)
{
    int i;

    if (s_uart1.used) {
        pc_uart_tcp_disconnect(&s_uart1);
    }
    for (i = 0; i < PC_UART_MAX; i++) {
        if (s_uart[i].used) {
            pc_uart_tcp_disconnect(&s_uart[i]);
        }
    }
    memset(s_uart, 0, sizeof(s_uart));
    memset(&s_uart1, 0, sizeof(s_uart1));
}
