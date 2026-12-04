/*
 * modbus_decode.h - 物模型二进制寄存器/位图编解码
 */

#ifndef MODBUS_DECODE_H
#define MODBUS_DECODE_H

#include "thing.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 按格式推导占用的寄存器个数（u8/i8/u16/i16/bcd=1，u32/i32/f32=2，f64=4） */
uint16_t modbus_fmt_regs(uint8_t fmt);

/*
 * 解码一个属性：
 *   base      寄存器块 / 位图块的起始地址（属性地址必须 >= base）
 *   regs/nregs 寄存器块；bits/nbits 线圈/离散输入位图（可为 NULL/0）
 *   out       工程值（bit 与线圈不乘 rate / 不加 correct）
 * 返回 0 成功；-1 参数非法或越界；-2 不支持的格式 / 非法 BCD。
 */
int modbus_property_decode(const thing_property_t *p, uint16_t base,
                 const uint16_t *regs, uint16_t nregs,
                 const uint8_t *bits, uint16_t nbits, float *out);

/*
 * 编码一个属性（modbus_decode 的逆过程）：
 *   rate/correct 先做逆变换，再按 fmt 校验范围与取整；
 *   bit / 线圈 / 离散输入只改目标位，保留其它位。
 * 返回 0 成功；-1 参数非法或越界；-2 不支持的格式；
 *      -3 值越界 / 非整数 / NaN。
 */
int modbus_property_encode(const thing_property_t *p, uint16_t base, float value,
                 uint16_t *regs, uint16_t nregs,
                 uint8_t *bits, uint16_t nbits);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_DECODE_H */
