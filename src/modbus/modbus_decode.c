/*
 * modbus_decode.c - 物模型二进制寄存器/位图编解码
 */

#include "modbus_decode.h"

#include <math.h>
#include <string.h>

/*
 * 按存储格式返回占用的 16 位寄存器个数：
 *   u32/i32/f32 = 2；f64 = 4；其余（u8/i8/u16/i16/bcd）= 1。
 * 该值既用于越界检查，也决定编码时写入的字数，必须与实际用字保持一致。
 */
uint16_t modbus_fmt_regs(uint8_t fmt)
{
    switch (fmt) {
    case THING_FMT_U32:
    case THING_FMT_I32:
    case THING_FMT_F32:
        return 2U;
    case THING_FMT_F64:
        return 4U;
    default:
        return 1U;
    }
}

/* BCD：四半字节 -> 0..9999；任一 nibble > 9 返回 -1 */
static int decode_bcd(uint16_t r, float *out)
{
    float v = 0.0f;
    uint8_t shift;

    for (shift = 0U; shift < 16U; shift = (uint8_t)(shift + 4U)) {
        uint16_t nib = (uint16_t)((r >> shift) & 0x0FU);

        if (nib > 9U) {
            return -1;
        }
    }
    v += (float)((r >> 12) & 0x0FU) * 1000.0f;
    v += (float)((r >> 8) & 0x0FU) * 100.0f;
    v += (float)((r >> 4) & 0x0FU) * 10.0f;
    v += (float)(r & 0x0FU);
    *out = v;
    return 0;
}

/*
 * 把一个 32 位量按寄存器字序拼装。
 * little_endian 表示“低 16 位在低地址”，即第一个寄存器是低字；
 * 否则第一个寄存器是高字（Modbus 传统大端字序）。
 * 调用方需保证 off + 1 在范围内（上层已统一做越界检查）。
 */
static uint32_t decode_u32(const thing_property_t *p, const uint16_t *regs,
                           uint16_t off)
{
    uint16_t a = regs[off];
    uint16_t b = regs[off + 1U];

    return p->little_endian ? (((uint32_t)b << 16) | a)
                            : (((uint32_t)a << 16) | b);
}

/*
 * 解码一个属性为工程值（float）。
 *
 * 地址换算：off = p->address - base；base 为该寄存器块/位图块的起始地址。
 * 线圈/离散输入从位图取位：off>>3 定位字节、off&7 定位字节内位序，
 * 低位对应较小地址（与 Modbus 线圈打包一致）。
 * 寄存器按 p->format 解释；little_endian 同时影响字节序（8/16 位按字节交换）
 * 与字序（32/64 位按字交换）；f32/f64 用 memcpy 做类型双关，避免严格别名问题。
 *
 * p->bit >= 1 时按“1 基位号”从原始字取位，不走 rate/correct（沿用旧语义）；
 * 否则输出 out = v * rate + correct（rate 为 0 时按 1 处理）。
 *
 * 返回 0 成功；-1 参数非法或越界；-2 不支持的格式或非法 BCD。
 * 并发：只读 p/regs/bits，不修改任何输入，可多任务并发调用。
 */
int modbus_property_decode(const thing_property_t *p, uint16_t base,
                 const uint16_t *regs, uint16_t nregs,
                 const uint8_t *bits, uint16_t nbits, float *out)
{
    uint16_t off;
    uint16_t need;
    uint32_t u32 = 0U;
    float v = 0.0f;

    if (p == NULL || out == NULL || p->address < base) {
        return -1;
    }
    off = (uint16_t)(p->address - base);

    /* 线圈 / 离散输入：位图取值 */
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        if (bits == NULL || off >= nbits) {
            return -1;
        }
        *out = (float)((bits[off >> 3] >> (off & 7U)) & 1U);
        return 0;
    }

    need = modbus_fmt_regs(p->format);
    if (regs == NULL || (uint32_t)off + need > nregs) {
        return -1;
    }

    switch (p->format) {
    case THING_FMT_U16: {
        uint16_t w = regs[off];

        if (p->little_endian) {
            w = (uint16_t)((w >> 8) | (w << 8));
        }
        v = (float)w;
        break;
    }
    case THING_FMT_I16: {
        uint16_t w = regs[off];

        if (p->little_endian) {
            w = (uint16_t)((w >> 8) | (w << 8));
        }
        v = (float)(int16_t)w;
        break;
    }
    case THING_FMT_U8: {
        uint16_t w = regs[off];

        if (p->little_endian) {
            w = (uint16_t)((w >> 8) | (w << 8));
        }
        v = (float)(w & 0x00FFU);
        break;
    }
    case THING_FMT_I8: {
        uint16_t w = regs[off];

        if (p->little_endian) {
            w = (uint16_t)((w >> 8) | (w << 8));
        }
        v = (float)(int8_t)(w & 0x00FFU);
        break;
    }
    case THING_FMT_BCD:
        if (decode_bcd(regs[off], &v) != 0) {
            return -2;
        }
        break;
    case THING_FMT_U32:
    case THING_FMT_I32:
    case THING_FMT_F32:
        u32 = decode_u32(p, regs, off);
        if (p->format == THING_FMT_F32) {
            memcpy(&v, &u32, sizeof(v));
        } else if (p->format == THING_FMT_I32) {
            v = (float)(int32_t)u32;
        } else {
            v = (float)u32;
        }
        break;
    case THING_FMT_F64: {
        uint64_t u64;
        double d;

        if (p->little_endian) {
            u64 = ((uint64_t)regs[off + 3U] << 48) |
                  ((uint64_t)regs[off + 2U] << 32) |
                  ((uint64_t)regs[off + 1U] << 16) | (uint64_t)regs[off];
        } else {
            u64 = ((uint64_t)regs[off] << 48) |
                  ((uint64_t)regs[off + 1U] << 32) |
                  ((uint64_t)regs[off + 2U] << 16) | (uint64_t)regs[off + 3U];
        }
        memcpy(&d, &u64, sizeof(d));
        v = (float)d;
        break;
    }
    default:
        return -2;
    }

    /* bit 位：1 基，按原始字取位（沿用旧语义，不做 rate/correct） */
    if (p->bit >= 1U) {
        uint32_t raw = (p->format == THING_FMT_U32 ||
                        p->format == THING_FMT_I32 ||
                        p->format == THING_FMT_F32)
                           ? u32
                           : (uint32_t)regs[off];

        *out = (float)((raw >> (p->bit - 1U)) & 1U);
        return 0;
    }

    *out = v * ((p->rate == 0.0f) ? 1.0f : p->rate) + p->correct;
    return 0;
}

/* 四舍五入（远离零） */
static int64_t round_i64(double d)
{
    return (int64_t)((d >= 0.0) ? d + 0.5 : d - 0.5);
}

/*
 * 按格式把一个原始值（已做 rate/correct 逆变换）编码进寄存器数组。
 * 8/16 位与 BCD 先四舍五入到整数并做范围检查，越界返回 -3；
 * 32/64 位浮点用 memcpy 取位模式，非有限值（NaN/Inf）直接拒绝。
 * little_endian 的语义与解码端严格对称（含高低字交换），
 * 否则 encode/decode 往返会得到错值。
 * 返回 0 成功；-2 不支持的格式；-3 值越界或非有限。
 */
static int encode_regs(const thing_property_t *p, uint16_t off,
                       uint16_t *regs, double raw)
{
    switch (p->format) {
    case THING_FMT_U16:
    case THING_FMT_U8:
    case THING_FMT_I16:
    case THING_FMT_I8:
    case THING_FMT_BCD: {
        int64_t r = round_i64(raw);
        uint16_t w;

        if (p->format == THING_FMT_BCD) {
            if (r < 0 || r > 9999) {
                return -3;
            }
            w = (uint16_t)(((r / 1000) % 10) << 12) |
                (uint16_t)(((r / 100) % 10) << 8) |
                (uint16_t)(((r / 10) % 10) << 4) |
                (uint16_t)(r % 10);
        } else if (p->format == THING_FMT_U8) {
            if (r < 0 || r > 255) {
                return -3;
            }
            w = (uint16_t)r;
        } else if (p->format == THING_FMT_I8) {
            if (r < INT8_MIN || r > INT8_MAX) {
                return -3;
            }
            w = (uint16_t)(uint8_t)(int8_t)r;
        } else if (p->format == THING_FMT_U16) {
            if (r < 0 || r > 65535) {
                return -3;
            }
            w = (uint16_t)r;
        } else {
            if (r < INT16_MIN || r > INT16_MAX) {
                return -3;
            }
            w = (uint16_t)(int16_t)r;
        }
        if (p->little_endian) {
            w = (uint16_t)((w >> 8) | (w << 8));
        }
        regs[off] = w;
        return 0;
    }
    case THING_FMT_U32:
    case THING_FMT_I32:
    case THING_FMT_F32: {
        uint32_t u32;

        if (p->format == THING_FMT_F32) {
            float f = (float)raw;

            if (!isfinite((double)f)) {
                return -3;
            }
            memcpy(&u32, &f, sizeof(u32));
        } else {
            int64_t r = round_i64(raw);

            if (p->format == THING_FMT_U32) {
                if (r < 0 || r > 4294967295LL) {
                    return -3;
                }
                u32 = (uint32_t)r;
            } else {
                if (r < INT32_MIN || r > INT32_MAX) {
                    return -3;
                }
                u32 = (uint32_t)(int32_t)r;
            }
        }
        if (p->little_endian) {
            regs[off] = (uint16_t)(u32 & 0xFFFFU);
            regs[off + 1U] = (uint16_t)(u32 >> 16);
        } else {
            regs[off] = (uint16_t)(u32 >> 16);
            regs[off + 1U] = (uint16_t)(u32 & 0xFFFFU);
        }
        return 0;
    }
    case THING_FMT_F64: {
        double d = raw;
        uint64_t u64;

        if (!isfinite(d)) {
            return -3;
        }
        memcpy(&u64, &d, sizeof(u64));
        if (p->little_endian) {
            regs[off] = (uint16_t)(u64 & 0xFFFFU);
            regs[off + 1U] = (uint16_t)((u64 >> 16) & 0xFFFFU);
            regs[off + 2U] = (uint16_t)((u64 >> 32) & 0xFFFFU);
            regs[off + 3U] = (uint16_t)(u64 >> 48);
        } else {
            regs[off] = (uint16_t)(u64 >> 48);
            regs[off + 1U] = (uint16_t)((u64 >> 32) & 0xFFFFU);
            regs[off + 2U] = (uint16_t)((u64 >> 16) & 0xFFFFU);
            regs[off + 3U] = (uint16_t)(u64 & 0xFFFFU);
        }
        return 0;
    }
    default:
        return -2;
    }
}

/* bit 位编码：读改写，保留其它位
 * p->bit 为 1 基位号：32 位格式允许 1..32，其余允许 1..16，越界返回 -3；
 * F64 不支持单 bit 操作（返回 -2）。 */
static int encode_bit(const thing_property_t *p, uint16_t off, float value,
                      uint16_t *regs)
{
    uint32_t mask;
    uint16_t shift = (uint16_t)(p->bit - 1U);
    bool wide = (p->format == THING_FMT_U32 || p->format == THING_FMT_I32 ||
                 p->format == THING_FMT_F32);

    if (shift > (wide ? 31U : 15U)) {
        return -3;
    }
    mask = (uint32_t)1U << shift;
    if (wide) {
        uint32_t u32 = decode_u32(p, regs, off);

        if (value != 0.0f) {
            u32 |= mask;
        } else {
            u32 &= ~mask;
        }
        if (p->little_endian) {
            regs[off] = (uint16_t)(u32 & 0xFFFFU);
            regs[off + 1U] = (uint16_t)(u32 >> 16);
        } else {
            regs[off] = (uint16_t)(u32 >> 16);
            regs[off + 1U] = (uint16_t)(u32 & 0xFFFFU);
        }
        return 0;
    }
    if (p->format == THING_FMT_F64) {
        return -2;
    }
    {
        uint16_t w = regs[off];

        if (value != 0.0f) {
            w |= (uint16_t)mask;
        } else {
            w &= (uint16_t)~mask;
        }
        regs[off] = w;
    }
    return 0;
}

/*
 * 将工程值编码回寄存器/位图（modbus_property_decode 的逆过程）。
 *
 * 先按 raw = (value - correct) / rate 做逆变换（rate 为 0 时按 1 处理）；
 * 线圈/离散输入与 bit 位只改目标位、保留其它位（读改写）。
 * 越界/非整数/NaN 由 encode_regs 统一返回 -3，且不会写入部分结果；
 * 因此失败后调用方原数据保持不变，可安全重试。
 *
 * 返回 0 成功；-1 参数非法或越界；-2 不支持的格式；-3 值非法。
 */
int modbus_property_encode(const thing_property_t *p, uint16_t base, float value,
                 uint16_t *regs, uint16_t nregs,
                 uint8_t *bits, uint16_t nbits)
{
    uint16_t off;
    uint16_t need;
    double raw;
    float rate;

    if (p == NULL || p->address < base) {
        return -1;
    }
    off = (uint16_t)(p->address - base);

    /* 线圈 / 离散输入：写位图 */
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        uint8_t mask;

        if (bits == NULL || off >= nbits) {
            return -1;
        }
        mask = (uint8_t)(1U << (off & 7U));
        if (value != 0.0f) {
            bits[off >> 3] |= mask;
        } else {
            bits[off >> 3] &= (uint8_t)~mask;
        }
        return 0;
    }

    need = modbus_fmt_regs(p->format);
    if (regs == NULL || (uint32_t)off + need > nregs) {
        return -1;
    }

    if (p->bit >= 1U) {
        return encode_bit(p, off, value, regs);
    }

    rate = (p->rate == 0.0f) ? 1.0f : p->rate;
    raw = ((double)value - (double)p->correct) / (double)rate;
    if (!isfinite(raw)) {
        return -3;
    }
    return encode_regs(p, off, regs, raw);
}
