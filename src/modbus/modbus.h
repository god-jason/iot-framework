#ifndef MODBUS_H
#define MODBUS_H

/*
 * Modbus RTU 协议公共部分。
 *
 * 帧格式：
 *   RTU: [slave][PDU][crc16_le]
 *
 * 本文件提供协议常量、CRC、请求组帧与响应解析；
 * 主站见 modbus_master.h，从站见 modbus_server.h。
 * 为便于使用，本头文件末尾会同时包含主站与从站接口。
 *
 * 字节序：所有多字节字段均为大端（网络序）；RTU 的 CRC 低字节在前。
 * 线圈：按字节打包，字节内低位对应较小地址。
 * 返回约定：0 成功；负值见 MODBUS_ERR_*；大于 0 表示对端返回的异常码。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 功能码 */
#define MODBUS_FC_READ_COILS           0x01  /* 读线圈 */
#define MODBUS_FC_READ_DISCRETE_INPUTS 0x02  /* 读离散输入 */
#define MODBUS_FC_READ_HOLDING_REGS    0x03  /* 读保持寄存器 */
#define MODBUS_FC_READ_INPUT_REGS      0x04  /* 读输入寄存器 */
#define MODBUS_FC_WRITE_SINGLE_COIL    0x05  /* 写单个线圈 */
#define MODBUS_FC_WRITE_SINGLE_REG     0x06  /* 写单个寄存器 */
#define MODBUS_FC_WRITE_MULTI_COILS    0x0F  /* 写多个线圈 */
#define MODBUS_FC_WRITE_MULTI_REGS     0x10  /* 写多个寄存器 */

/* 异常码（响应功能码最高位置 1 后跟随的 1 字节） */
#define MODBUS_EX_ILLEGAL_FUNCTION     0x01  /* 不支持的功能码 */
#define MODBUS_EX_ILLEGAL_DATA_ADDR    0x02  /* 地址越界/未映射 */
#define MODBUS_EX_ILLEGAL_DATA_VALUE   0x03  /* 数量或取值非法 */
#define MODBUS_EX_DEVICE_FAILURE       0x04  /* 从站内部执行失败 */

/* 返回值（负值）；返回值 > 0 时表示 Modbus 异常码 */
#define MODBUS_ERR_PARAM               (-1)  /* 参数非法 */
#define MODBUS_ERR_TRANSPORT           (-2)  /* 链路收发失败/超时 */
#define MODBUS_ERR_FRAME               (-3)  /* 帧格式或校验错误 */
#define MODBUS_ERR_RANGE               (-4)  /* 地址/区间不匹配 */
#define MODBUS_ERR_NO_MEMORY           (-5)  /* 映射表已满 */

/* RTU ADU 上限：地址(1) + PDU(253) + CRC(2) */
#define MODBUS_RTU_MAX_ADU             256U

/* RTU 帧间隔（3.5 字符时间，毫秒）：9600bps 约 4ms */
#ifndef MODBUS_RTU_GAP_MS
#define MODBUS_RTU_GAP_MS             4U
#endif

/*
 * 计算 Modbus CRC16（多项式 0xA001 反射算法，初值 0xFFFF）。
 * 参数：data 数据首地址；len 字节数。
 * 返回：CRC16 值。
 */
uint16_t modbus_crc16(const uint8_t *data, uint32_t len);

/* 构建请求 ADU（RTU：slave+PDU+CRC）。
 * data/data_len 仅对写功能码有意义（线圈按位打包 / 寄存器按大端 uint16）。
 * 返回 0 成功，out_len 为完整 ADU 长度。 */
int modbus_build_request(uint8_t slave, uint8_t fc,
                         uint16_t addr, uint16_t qty,
                         const uint8_t *data, uint16_t data_len,
                         uint8_t *out, uint32_t capacity, uint32_t *out_len);

/* ================= 流式收发（字节流 <-> ADU） ================= */
/*
 * 写出一帧 ADU。
 * 参数：io 字节流；adu/len 待发送的 ADU。
 * 返回：写入字节数（>0）；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_TRANSPORT 写失败。
 */
int modbus_write_frame(stream_t *io, const uint8_t *adu, uint32_t len);

/*
 * 从字节流读一帧 Modbus RTU ADU。
 * 参数：io 字节流；rx/cap 接收缓冲及容量；out_len 输出帧长；
 *       timeout_ms 等待响应（首字节）的超时；gap_ms RTU 帧间隔（3.5T）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_TRANSPORT 超时/读失败；
 *       MODBUS_ERR_FRAME 帧长不足。
 * 说明：读首字节后按字节间隔判定帧尾；首字节用 timeout_ms，后续用 gap_ms。
 */
int modbus_read_frame(stream_t *io, uint8_t *rx, uint32_t cap,
                      uint32_t *out_len, uint32_t timeout_ms, uint32_t gap_ms);

/* ================= 内部帧工具（主站/从站实现共用） ================= */

/* 大端写入/读取 16 位（内联，避免小函数调用开销） */
static inline void modbus_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

static inline uint16_t modbus_get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* 计算 qty 个线圈/离散输入打包所需的字节数，即 ceil(qty/8) */
uint32_t modbus_bits_to_bytes(uint16_t qty);

/* 解 RTU 帧并抽出 PDU；返回负值表示非法帧 */
int modbus_unframe_adu(uint8_t *slave,
                       const uint8_t *adu, uint32_t len,
                       const uint8_t **pdu, uint32_t *pdu_len);

#ifdef __cplusplus
}
#endif

#include "modbus_master.h"
#include "modbus_server.h"

#endif /* MODBUS_H */
