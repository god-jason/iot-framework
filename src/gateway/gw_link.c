/*
 * gw_link.c - 连接抽象：UART / TCP 统一成 stream_t 字节流
 *
 * 设计要点：
 *   - 每个 link 内嵌一个 stream_t（read/write/close），上层只认字节流；
 *   - 底层句柄按 link->index 存静态数组，避免动态分配；
 *   - TCP 用 MBAP 长度域定帧，RTU 用字节间隔（3.5T 的工程兜底 20ms）定帧；
 *   - 超时统一走 ros_port_now_ms()（PC 端跟真实时间，MCU 端等 tick）。
 */

#include "gw_link.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "net.h"
#include "hal_uart.h"

#include <string.h>

/* RTU 帧内字节间隔上限（3.5 字符的工程兜底） */
#define GW_RTU_GAP_MS   20U
/* TCP 单次收包等待（毫秒），由外层用总超时控制 */
#define GW_TCP_SLICE_MS 50U

/* 板级可选钩子：未实现时 RTU 链路不可用（TCP 不受影响） */
extern int hal_uart_transmit(hal_uart_t *handle, const uint8_t *data,
                             size_t length, uint32_t timeout)
    __attribute__((weak));
extern int hal_uart_receive(hal_uart_t *handle, uint8_t *data,
                            size_t length, uint32_t timeout)
    __attribute__((weak));
extern hal_uart_t *board_shell_uart(void) __attribute__((weak));

/* ============================== 后端静态存储 ============================== */

static net_sock_t  s_sock[GW_MAX_LINKS];
static hal_uart_t *s_uart[GW_MAX_LINKS];

static gw_link_t *link_of(stream_t *io)
{
    return (io != NULL) ? (gw_link_t *)io->user : NULL;
}

/* ============================== TCP 回调 ============================== */

static int tcp_read(stream_t *io, void *buf, uint32_t len)
{
    gw_link_t *l = link_of(io);
    int n;

    if (l == NULL || len == 0U) {
        return 0;
    }
    n = net_recv(&s_sock[l->index], buf, len, GW_TCP_SLICE_MS);
    if (n > 0) {
        l->rx_bytes += (uint32_t)n;
    }
    return (n < 0) ? -1 : n;              /* 0 = 本轮无数据 */
}

static int tcp_write(stream_t *io, const void *buf, uint32_t len)
{
    gw_link_t *l = link_of(io);
    int n;

    if (l == NULL || len == 0U) {
        return 0;
    }
    n = net_send(&s_sock[l->index], buf, len);
    if (n == (int)len) {
        l->tx_bytes += len;
        return n;
    }
    l->errors++;
    return -1;
}

static int tcp_close(stream_t *io)
{
    gw_link_t *l = link_of(io);

    if (l != NULL) {
        (void)net_close(&s_sock[l->index]);
        l->opened = false;
    }
    return 0;
}

/* ============================== RTU 回调 ============================== */

static int rtu_read(stream_t *io, void *buf, uint32_t len)
{
    gw_link_t *l = link_of(io);
    hal_uart_t *u;

    if (l == NULL || len == 0U || hal_uart_receive == NULL) {
        return -1;
    }
    u = s_uart[l->index];
    if (u == NULL) {
        return -1;
    }
    if (hal_uart_receive(u, (uint8_t *)buf, len, 2U) != 0) {
        return 0;                          /* 超时：本轮无数据 */
    }
    l->rx_bytes += len;
    return (int)len;
}

static int rtu_write(stream_t *io, const void *buf, uint32_t len)
{
    gw_link_t *l = link_of(io);
    hal_uart_t *u;

    if (l == NULL || len == 0U || hal_uart_transmit == NULL) {
        return -1;
    }
    u = s_uart[l->index];
    if (u == NULL) {
        return -1;
    }
    if (hal_uart_transmit(u, (const uint8_t *)buf, len, l->timeout_ms) != 0) {
        l->errors++;
        return -1;
    }
    l->tx_bytes += len;
    return (int)len;
}

static int rtu_close(stream_t *io)
{
    gw_link_t *l = link_of(io);

    if (l != NULL) {
        s_uart[l->index] = NULL;           /* 串口归板级所有，不关闭 */
        l->opened = false;
    }
    return 0;
}

/* ============================== 解析 / 打开 / 关闭 ============================== */

static const char *v_obj_str(const var_t *obj, const char *key)
{
    const var_t *v = var_object_get(obj, key);

    return (v != NULL && v->type == VAR_STRING) ? v->value.s : NULL;
}

static double v_obj_num(const var_t *obj, const char *key, double def)
{
    const var_t *v = var_object_get(obj, key);

    if (v == NULL) {
        return def;
    }
    switch (v->type) {
    case VAR_INT32:
        return (double)v->value.i32;
    case VAR_UINT32:
        return (double)v->value.u32;
    case VAR_FLOAT32:
        return (double)v->value.f32;
    case VAR_FLOAT64:
        return v->value.f64;
    case VAR_INT16:
        return (double)v->value.i16;
    case VAR_UINT16:
        return (double)v->value.u16;
    default:
        return def;
    }
}

int gw_link_parse(gw_link_t *link, const var_t *obj)
{
    const char *s;

    if (link == NULL || obj == NULL) {
        return GW_ERR_PARAM;
    }
    memset(link, 0, sizeof(*link));

    s = v_obj_str(obj, "id");
    if (s == NULL) {
        return GW_ERR_JSON;
    }
    str_copy(link->id, sizeof(link->id), s);

    s = v_obj_str(obj, "protocol");
    str_copy(link->protocol, sizeof(link->protocol),
             (s != NULL) ? s : "modbus-tcp");
    link->kind = str_icmp(link->protocol, "modbus-rtu") ? GW_LINK_RTU
                                                        : GW_LINK_TCP;

    s = v_obj_str(obj, "host");
    str_copy(link->host, sizeof(link->host), (s != NULL) ? s : "127.0.0.1");
    link->port = (uint16_t)v_obj_num(obj, "port", 502);

    s = v_obj_str(obj, "uart");
    str_copy(link->uart, sizeof(link->uart), (s != NULL) ? s : "uart2");
    link->baud = (uint32_t)v_obj_num(obj, "baud", 9600);
    s = v_obj_str(obj, "parity");
    link->parity = (s != NULL) ? s[0] : 'N';
    link->stop = (uint8_t)v_obj_num(obj, "stop", 1);

    link->timeout_ms = (uint32_t)v_obj_num(obj, "timeout_ms",
                                           GW_DEFAULT_TIMEOUT);
    if (link->timeout_ms == 0U) {
        link->timeout_ms = GW_DEFAULT_TIMEOUT;
    }

    /* 绑定统一字节流 */
    link->io.user = link;
    if (link->kind == GW_LINK_RTU) {
        link->io.read = rtu_read;
        link->io.write = rtu_write;
        link->io.close = rtu_close;
    } else {
        link->io.read = tcp_read;
        link->io.write = tcp_write;
        link->io.close = tcp_close;
    }
    return GW_OK;
}

int gw_link_open(gw_link_t *link)
{
    if (link == NULL || link->index >= GW_MAX_LINKS) {
        return GW_ERR_PARAM;
    }
    if (link->opened) {
        return GW_OK;                      /* 幂等 */
    }
    if (link->kind == GW_LINK_RTU) {
        s_uart[link->index] = (board_shell_uart != NULL) ? board_shell_uart()
                                                         : NULL;
        /* 串口由板级初始化；这里只登记句柄，收发时再判空 */
        link->opened = true;
        return GW_OK;
    }

    memset(&s_sock[link->index], 0, sizeof(net_sock_t));
    if (net_open(&s_sock[link->index], NET_TCP, link->host, link->port,
                 link->timeout_ms) != NET_OK) {
        link->errors++;
        return GW_ERR_BUS;
    }
    link->opened = true;
    return GW_OK;
}

void gw_link_close(gw_link_t *link)
{
    if (link == NULL || !link->opened) {
        return;
    }
    if (link->io.close != NULL) {
        (void)link->io.close(&link->io);
    }
    link->opened = false;
}

/* ============================== 收发 ============================== */

int gw_link_write(gw_link_t *link, const void *buf, uint32_t len)
{
    if (link == NULL || !link->opened || link->io.write == NULL) {
        return -1;
    }
    return link->io.write(&link->io, buf, len);
}

int gw_link_read(gw_link_t *link, void *buf, uint32_t len, uint32_t timeout_ms)
{
    uint32_t start;

    if (link == NULL || !link->opened || link->io.read == NULL || len == 0U) {
        return -1;
    }
    start = ros_port_now_ms();
    for (;;) {
        int n = link->io.read(&link->io, buf, len);

        if (n > 0) {
            return n;
        }
        if (n < 0) {
            return -1;
        }
        if ((ros_port_now_ms() - start) >= timeout_ms) {
            return 0;                      /* 超时 */
        }
        ros_sleep_ms(1U);
    }
}

/* 读满 exactly 字节；返回 0 成功，-1 超时/错误 */
static int read_exact(gw_link_t *link, uint8_t *buf, uint32_t len,
                      uint32_t timeout_ms)
{
    uint32_t got = 0U;
    uint32_t start = ros_port_now_ms();

    while (got < len) {
        uint32_t left = timeout_ms - (ros_port_now_ms() - start);
        int n;

        if ((int32_t)left <= 0) {
            return -1;
        }
        n = gw_link_read(link, buf + got, len - got, left);
        if (n <= 0) {
            return -1;
        }
        got += (uint32_t)n;
    }
    return 0;
}

int gw_link_read_frame(gw_link_t *link, uint8_t *rx, uint32_t cap,
                       uint32_t *out_len, uint32_t timeout_ms)
{
    if (link == NULL || rx == NULL || out_len == NULL || cap < 5U) {
        return -1;
    }

    if (link->kind == GW_LINK_TCP) {
        uint32_t need;
        uint32_t start = ros_port_now_ms();

        if (read_exact(link, rx, 6U, timeout_ms) != 0) {
            return -1;
        }
        need = 6U + (((uint32_t)rx[4] << 8) | rx[5]);
        if (need > cap) {
            return -1;
        }
        if (need > 6U &&
            read_exact(link, rx + 6U, need - 6U,
                       timeout_ms - (ros_port_now_ms() - start)) != 0) {
            return -1;
        }
        *out_len = need;
        link->frames++;
        return 0;
    }

    /* RTU：首字节 + 按需补齐 + 字节间隔判帧结束 */
    {
        uint32_t got = 0U;
        uint32_t start = ros_port_now_ms();
        uint32_t need = 0U;

        for (;;) {
            uint32_t left = timeout_ms - (ros_port_now_ms() - start);
            int n;

            if ((int32_t)left <= 0 || got >= cap) {
                break;
            }
            n = gw_link_read(link, rx + got, cap - got,
                             (got == 0U) ? left : GW_RTU_GAP_MS);
            if (n <= 0) {
                break;                     /* 首字节超时或帧间隔结束 */
            }
            got += (uint32_t)n;

            if (need == 0U && got >= 3U) {
                if ((rx[1] & 0x80U) != 0U) {
                    need = 5U;             /* 异常响应：addr+fc+code+crc */
                } else if (rx[1] == 0x01U || rx[1] == 0x02U ||
                           rx[1] == 0x03U || rx[1] == 0x04U) {
                    need = 3U + rx[2] + 2U; /* 读响应：字节数 + CRC */
                } else if (rx[1] == 0x05U || rx[1] == 0x06U) {
                    need = 8U;
                } else if (rx[1] == 0x0FU || rx[1] == 0x10U) {
                    need = 8U;
                } else {
                    need = 8U;
                }
            }
            if (need != 0U && got >= need) {
                break;
            }
        }
        if (got < 5U) {
            link->errors++;
            return -1;
        }
        *out_len = got;
        link->frames++;
        return 0;
    }
}
