/*
 * gateway_link.h - 采集连接（UART / TCP）统一为 stream_t 字节流
 *
 * 一个 link 对应一条物理/逻辑通道，底层字节流由 src/stream 提供：
 *   - modbus-rtu ：uart_stream（hal_uart），RTU 用 3.5 字符间隔判帧；
 *   - modbus-tcp ：net_stream（net_*），TCP 用 MBAP 长度域定帧。
 *
 * 链路只负责"提供字节流 + 收发统计"，定帧规则由 modbus 层处理
 * （modbus_read_frame / modbus_write_frame）。
 */

#ifndef GATEWAY_LINK_H
#define GATEWAY_LINK_H

#include <stdint.h>
#include <stdbool.h>

#include "ros_io.h"
#include "var.h"
#include "struct.h"
#include "net_stream.h"
#include "uart_stream.h"
#include "gateway_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 链路类型（由 protocol 字段推导） */
typedef enum {
    GATEWAY_LINK_TCP = 0,
    GATEWAY_LINK_RTU = 1
} gateway_link_kind_t;

/* 链路配置（可持久化/JSON 映射部分） */
#define LINK_BASE_FIELDS(X) \
    X(uint8,  kind, 0) \
    X(string, id, "", GATEWAY_ID_MAX) \
    X(string, protocol, "modbus-rtu", 16) \
    X(string, host, "127.0.0.1", GATEWAY_NAME_MAX) \
    X(uint16, port, 502) \
    X(string, uart, "uart2", GATEWAY_UART_MAX) \
    X(uint32, baud, 9600) \
    X(uint8,  data_bits, 8) \
    X(string, parity, "N", 2) \
    X(uint8,  stop, 1) \
    X(uint32, timeout_ms, GATEWAY_DEFAULT_TIMEOUT) \
    X(uint32, gap_ms, 0)
STRUCT_DEFINE(link_base_t, LINK_BASE_FIELDS)
#undef LINK_BASE_FIELDS

/* 链路：配置 + 运行期字节流/统计 */
typedef struct gateway_link {
    link_base_t base;                     /* kind/id/protocol/host/port/uart/... */

    uint8_t  index;                       /* 在主站表中的下标 */
    bool     opened;

    /* 底层字节流：TCP 用 net_stream，串口用 uart_stream */
    stream_t     *io;                     /* 当前字节流（未打开时为 NULL） */
    net_stream_t  net_io;                 /* TCP 流对象 */
    uart_stream_t uart_io;                /* 串口流对象 */

    /* 统计 */
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t frames;
    uint32_t errors;
} gateway_link_t;

/* 解析 links.json 的一个元素（不打开连接） */
int  gateway_link_parse(gateway_link_t *link, const var_t *obj);

/* 打开/关闭底层连接（TCP 建连；RTU 绑定板级串口） */
int  gateway_link_open(gateway_link_t *link);
void gateway_link_close(gateway_link_t *link);

/* 取得底层字节流（供 modbus 主站收发）；未打开时返回 NULL */
stream_t *gateway_link_stream(gateway_link_t *link);

/* 写全部字节：返回写入字节数，<0 失败 */
int  gateway_link_write(gateway_link_t *link, const void *buf, uint32_t len);

/*
 * 读至少 1 字节（最多 len），timeout_ms 为等待上限；超时返回 0。
 * 一般由 modbus 层直接读写字节流，此接口用于自定义协议。
 */
int  gateway_link_read(gateway_link_t *link, void *buf, uint32_t len, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_LINK_H */
