/*
 * gateway_link.c - 连接抽象：UART / TCP 统一成 stream_t 字节流
 *
 * 设计要点：
 *   - 底层字节流来自 src/stream：TCP 用 net_stream，串口用 uart_stream；
 *   - link 只负责"提供字节流 + 收发统计"，定帧规则交给 modbus 层
 *     （TCP 按 MBAP 长度域，RTU 按 3.5T 字符间隔）；
 *   - 串口句柄由板级提供（board_uart_by_name / board_shell_uart 弱符号）。
 */

#include "gateway_link.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "net_stream.h"
#include "uart_stream.h"
#include "hal_uart.h"

#include <string.h>

/* 板级可选钩子：未实现时 RTU 链路不可用（TCP 不受影响） */
extern hal_uart_t *board_shell_uart(void) __attribute__((weak));
extern hal_uart_t *board_uart_by_name(const char *name) __attribute__((weak));

/*
 * RTU 帧间隔（3.5 字符时间，毫秒）：
 *   规范：波特率 > 19200 固定 1.75ms，取 2ms；
 *   其余按 3.5 * 11 位/字符 换算（9600 -> 5ms）。
 */
static uint32_t rtu_gap_ms(uint32_t baud)
{
    if (baud == 0U) {
        baud = 9600U;
    }
    if (baud > 19200U) {
        return 2U;
    }
    return (38500U + baud - 1U) / baud;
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

int gateway_link_parse(gateway_link_t *link, const var_t *obj)
{
    const char *s;

    if (link == NULL || obj == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    memset(link, 0, sizeof(*link));

    s = v_obj_str(obj, "id");
    if (s == NULL) {
        return GATEWAY_ERR_JSON;
    }
    str_copy(link->base.id, sizeof(link->base.id), s);

    /*
     * 类型：type = "tcp" | "serial"（缺省时回退旧写法 protocol =
     * "modbus-tcp" | "modbus-rtu"，再按 uart 字段是否存在推断）。
     */
    s = v_obj_str(obj, "type");
    if (s == NULL) {
        s = v_obj_str(obj, "protocol");
    }
    if (s != NULL && (str_icmp(s, "serial") || str_icmp(s, "rtu") ||
                      str_icmp(s, "modbus-rtu"))) {
        link->base.kind = GATEWAY_LINK_RTU;
        str_copy(link->base.protocol, sizeof(link->base.protocol), "modbus-rtu");
    } else if (s != NULL) {
        link->base.kind = GATEWAY_LINK_TCP;
        str_copy(link->base.protocol, sizeof(link->base.protocol), "modbus-tcp");
    } else if (v_obj_str(obj, "uart") != NULL) {
        link->base.kind = GATEWAY_LINK_RTU;
        str_copy(link->base.protocol, sizeof(link->base.protocol), "modbus-rtu");
    } else {
        link->base.kind = GATEWAY_LINK_TCP;
        str_copy(link->base.protocol, sizeof(link->base.protocol), "modbus-tcp");
    }

    /* TCP：服务器地址 + 端口 */
    s = v_obj_str(obj, "host");
    str_copy(link->base.host, sizeof(link->base.host), (s != NULL) ? s : "127.0.0.1");
    link->base.port = (uint16_t)v_obj_num(obj, "port", 502);

    /* 串口：口名 + 波特率 + 字长 + 校验 + 停止位 */
    s = v_obj_str(obj, "uart");
    str_copy(link->base.uart, sizeof(link->base.uart), (s != NULL) ? s : "uart2");
    link->base.baud = (uint32_t)v_obj_num(obj, "baud", 9600);
    link->base.data_bits = (uint8_t)v_obj_num(obj, "data_bits", 8);
    if (link->base.data_bits != 7U && link->base.data_bits != 8U) {
        link->base.data_bits = 8U;
    }
    s = v_obj_str(obj, "parity");
    str_copy(link->base.parity, sizeof(link->base.parity),
             (s != NULL) ? s : "N");
    link->base.stop = (uint8_t)v_obj_num(obj, "stop_bits",
                                    v_obj_num(obj, "stop", 1));

    link->base.timeout_ms = (uint32_t)v_obj_num(obj, "timeout_ms",
                                           GATEWAY_DEFAULT_TIMEOUT);
    if (link->base.timeout_ms == 0U) {
        link->base.timeout_ms = GATEWAY_DEFAULT_TIMEOUT;
    }
    /* RTU 帧间隔：按波特率推算（3.5 字符时间） */
    link->base.gap_ms = rtu_gap_ms(link->base.baud);

    return GATEWAY_OK;
}

int gateway_link_open(gateway_link_t *link)
{
    if (link == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (link->opened) {
        return GATEWAY_OK;                      /* 幂等 */
    }

    if (link->base.kind == GATEWAY_LINK_RTU) {
        hal_uart_t *u = NULL;

        /* 优先按名字取串口；没有就兜底用控制台串口 */
        if (board_uart_by_name != NULL) {
            u = board_uart_by_name(link->base.uart);
        }
        if (u == NULL && board_shell_uart != NULL) {
            u = board_shell_uart();
        }
        if (u == NULL) {
            link->errors++;
            return GATEWAY_ERR_BUS;
        }
        /* 串口归板级所有：attach 不接管，close 只解绑 */
        if (uart_stream_attach(&link->uart_io, u, link->base.timeout_ms) != 0) {
            link->errors++;
            return GATEWAY_ERR_BUS;
        }
        link->io = (stream_t *)&link->uart_io;
    } else {
        if (net_stream_open(&link->net_io, link->base.host, link->base.port,
                            link->base.timeout_ms) != 0) {
            link->errors++;
            return GATEWAY_ERR_BUS;
        }
        link->io = (stream_t *)&link->net_io;
    }

    link->opened = true;
    return GATEWAY_OK;
}

void gateway_link_close(gateway_link_t *link)
{
    if (link == NULL || !link->opened) {
        return;
    }
    if (link->base.kind == GATEWAY_LINK_RTU) {
        uart_stream_close(&link->uart_io);         /* 只解绑，不关板级串口 */
    } else {
        net_stream_close(&link->net_io);
    }
    link->io = NULL;
    link->opened = false;
}

/* ============================== 收发 ============================== */

stream_t *gateway_link_stream(gateway_link_t *link)
{
    return (link != NULL) ? link->io : NULL;
}

int gateway_link_write(gateway_link_t *link, const void *buf, uint32_t len)
{
    int n;

    if (link == NULL || !link->opened || link->io == NULL) {
        return -1;
    }
    n = stream_write(link->io, buf, len);
    if (n == (int)len) {
        link->tx_bytes += len;
        return n;
    }
    link->errors++;
    return (n > 0) ? n : -1;
}

int gateway_link_read(gateway_link_t *link, void *buf, uint32_t len, uint32_t timeout_ms)
{
    uint32_t start;

    if (link == NULL || !link->opened || link->io == NULL || len == 0U) {
        return -1;
    }
    start = ros_port_now_ms();
    for (;;) {
        int n = stream_read(link->io, buf, len, 0U);

        if (n > 0) {
            link->rx_bytes += (uint32_t)n;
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
