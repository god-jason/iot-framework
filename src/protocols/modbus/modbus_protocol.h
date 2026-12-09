/*
 * modbus_protocol.h - Modbus 的 protocol_t 适配（注册到 src/protocols/protocol）
 *
 * 把 src/protocols/protocol 的操作表映射到 src/protocols/modbus 主站：
 *   create(io, config)  直接分配一个 modbus_master_t 作为实例上下文；
 *                       config 可含 "address"（从站地址）、"timeout_ms"、"gap_ms"
 *   read(address, reg, len, out, out_len)
 *                       address 为寄存器/线圈起始地址，reg 为 THING_REG_*，
 *                       len 为数量；out 为 u16 寄存器数组或位图缓冲
 *   write(address, reg, data, len)
 *                       仅支持保持寄存器：len 为字节数，data 为 u16 数组；
 *                       单寄存器走 FC06，多寄存器走 FC10
 *   decode/encode       按物模型在"寄存器镜像"（u16 数组，len 为字节数）
 *                       与 var 对象之间转换
 *   destroy(ctx)        释放上下文（字节流由调用方持有，不关闭）
 *
 * 返回码：PROTOCOL_OK；负值见 PROTOCOL_ERR_*；read/write 遇到从站异常时
 * 透传 Modbus 异常码（>0）。
 */

#ifndef MODBUS_PROTOCOL_H
#define MODBUS_PROTOCOL_H

#include <stdint.h>

#include "protocol.h"
#include "vec.h"
#include "thing.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 默认响应超时（毫秒） */
#ifndef MODBUS_PROTO_DEFAULT_TIMEOUT
#define MODBUS_PROTO_DEFAULT_TIMEOUT  1000U
#endif

/* 默认从站地址 */
#ifndef MODBUS_PROTO_DEFAULT_ADDRESS
#define MODBUS_PROTO_DEFAULT_ADDRESS  1U
#endif

/* 取 modbus 协议描述（静态常量，可直接 protocol_register） */
const protocol_t *modbus_protocol(void);

/*
 * 注册 modbus 协议到协议注册表（幂等）。
 * 返回 PROTOCOL_OK / PROTOCOL_ERR_*。
 * 说明：注册由应用入口（app_main）统一调用，库内部不做隐式注册。
 */
int modbus_protocol_register(void);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_PROTOCOL_H */
