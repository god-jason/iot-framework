/*
 * thing_link.h - 链路定义（串口）
 *
 * 描述一条主站链路所需的静态配置，可经 struct_json 直接映射 JSON，
 * 也可作为 config 的二进制存储结构。运行期字节流由 gateway 按
 * uart/baudrate/parity/bits/stop_bits 打开串口创建。
 */

#ifndef THING_LINK_H
#define THING_LINK_H

#include <stdint.h>

#include "thing.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 校验方式（与 hal_uart_parity_e 对齐） */
typedef enum {
    LINK_PARITY_NONE = 0,
    LINK_PARITY_EVEN = 1,
    LINK_PARITY_ODD = 2
} link_parity_t;

extern const st_enum_t link_parity_enum;

/* 协议类型：1 = modbus，2 = dlt645，3 = cjt188（按需继续扩展） */
typedef enum {
    LINK_PROTO_NONE = 0,
    LINK_PROTO_MODBUS = 1,
    LINK_PROTO_DLT645 = 2,
    LINK_PROTO_CJT188 = 3
} link_proto_t;

extern const st_enum_t link_protocol_enum;

/*
 * id          链路标识（设备通过 link_id 归属到主站）
 * protocol    协议类型（LINK_PROTO_*，默认 0 = 未指定，网关按 modbus 处理）
 * uart        串口编号（0 基）
 * baudrate    波特率
 * parity      校验方式
 * bits        数据位（7/8/9）
 * stop_bits   停止位（1/2）
 * timeout_ms  事务超时
 */
#define LINK_FIELDS(X) \
    X(string,  id, "", THING_ID_MAX) \
    X(enum8,   protocol, &link_protocol_enum) \
    X(uint8,   uart, 0) \
    X(uint32,  baudrate, 9600) \
    X(enum16,  parity, &link_parity_enum) \
    X(uint16,  bits, 8) \
    X(uint16,  stop_bits, 1) \
    X(uint16,  timeout_ms, 500)
STRUCT_DEFINE(link_t, LINK_FIELDS)
#undef LINK_FIELDS

/* 连接数组（配置文件 links 段）*/
#define LINKS_FIELDS(X) \
    X(vec_obj, links, link_t)
STRUCT_DEFINE(links_t, LINKS_FIELDS)
#undef LINKS_FIELDS

#ifdef __cplusplus
}
#endif

#endif /* THING_LINK_H */
