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

typedef struct gateway_link {
    uint8_t  index;                       /* 在主站表中的下标 */
    char     id[GATEWAY_ID_MAX];
    char     protocol[16];                /* modbus-tcp / modbus-rtu */
    char     host[GATEWAY_NAME_MAX];
    uint16_t port;
    char     uart[GATEWAY_UART_MAX];
    uint32_t baud;
    uint8_t  data_bits;                   /* 数据位：7 / 8 */
    char     parity;                      /* N / E / O */
    uint8_t  stop;                        /* 1 / 2 */
    uint32_t timeout_ms;                  /* 单事务超时 */
    uint32_t gap_ms;                      /* RTU 帧间隔（3.5T），按波特率推算 */

    uint8_t  kind;                        /* gateway_link_kind_t */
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
