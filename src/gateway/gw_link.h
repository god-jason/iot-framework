/*
 * gw_link.h - 采集连接（UART / TCP）统一为 stream_t 字节流
 *
 * 一个 link 对应一条物理/逻辑通道：
 *   - modbus-rtu ：串口（hal_uart），带 3.5 字符空闲判帧；
 *   - modbus-tcp ：TCP 连接（net_*），带 MBAP 长度定帧。
 *
 * 上层（gw_bus）只通过本文件的 io / read_frame 访问链路，不关心底层差异。
 */

#ifndef GW_LINK_H
#define GW_LINK_H

#include <stdint.h>
#include <stdbool.h>

#include "ros_io.h"
#include "var.h"
#include "gw_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 链路类型（由 protocol 字段推导） */
typedef enum {
    GW_LINK_TCP = 0,
    GW_LINK_RTU = 1
} gw_link_kind_t;

typedef struct gw_link {
    uint8_t  index;                       /* 在 bus 中的下标（静态后端数组用） */
    char     id[GW_ID_MAX];
    char     protocol[16];                /* modbus-tcp / modbus-rtu */
    char     host[GW_NAME_MAX];
    uint16_t port;
    char     uart[GW_UART_MAX];
    uint32_t baud;
    char     parity;                      /* N / E / O */
    uint8_t  stop;                        /* 1 / 2 */
    uint32_t timeout_ms;                  /* 单事务超时 */

    uint8_t  kind;                        /* gw_link_kind_t */
    bool     opened;
    stream_t io;                          /* 统一字节流：read/write/close */

    /* 统计 */
    uint32_t tx_bytes;
    uint32_t rx_bytes;
    uint32_t frames;
    uint32_t errors;
} gw_link_t;

/* 从设备表 JSON 的 links[] 元素解析配置（不打开连接） */
int  gw_link_parse(gw_link_t *link, const var_t *obj);

/* 打开/关闭底层连接（TCP 建连；RTU 绑定板级串口） */
int  gw_link_open(gw_link_t *link);
void gw_link_close(gw_link_t *link);

/* 写全部字节：返回写入字节数，<0 失败 */
int  gw_link_write(gw_link_t *link, const void *buf, uint32_t len);

/*
 * 读至少 1 字节（最多 len），timeout_ms 为等待上限；超时返回 0。
 * 用于 MBAP 头 / RTU 首字节这类"按需等待"的场景。
 */
int  gw_link_read(gw_link_t *link, void *buf, uint32_t len, uint32_t timeout_ms);

/*
 * 读一整帧 Modbus ADU：
 *   - TCP：先读 6 字节 MBAP 头，再按长度域补齐；
 *   - RTU：读到字节间隔 > 3.5T（工程上 20ms）或达到协议长度。
 * 返回 0 成功（out_len 为实际长度）；-1 超时/错误。
 */
int  gw_link_read_frame(gw_link_t *link, uint8_t *rx, uint32_t cap,
                        uint32_t *out_len, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* GW_LINK_H */
