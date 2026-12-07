/*
 * modbus_server_if.c - 从站回调接口（一次性处理一条 RTU ADU）
 *
 * 由应用实现 modbus_server_if_t，直接提供线圈/寄存器数据。
 */

#include "modbus_server.h"

#include <string.h>

/*
 * 构造异常响应 PDU：[fc|0x80][异常码]。
 * 返回：固定的响应 PDU 长度 2。
 */
static uint32_t slave_exception(uint8_t fc, uint8_t code, uint8_t *pdu)
{
    pdu[0] = (uint8_t)(fc | 0x80);
    pdu[1] = code;
    return 2;
}

/*
 * 按功能码处理请求 PDU，生成响应 PDU（位于 out，容量由上层保证）。
 * 返回：响应 PDU 长度；0 表示帧不完整、不应回复（也不返回异常）。
 */
static uint32_t slave_pdu(const modbus_server_if_t *iface,
                          const uint8_t *pdu, uint32_t pdu_len,
                          uint8_t *out, uint32_t capacity)
{
    uint8_t fc;
    uint16_t addr;
    /* bits/regs 不会同时使用：合并后单帧栈占用从 506B 降到 256B */
    union {
        uint8_t  bits[256];
        uint16_t regs[125];
    } buf;

    if (pdu_len < 2 || iface == NULL) {
        return 0;
    }
    if (capacity < 2U) {
        return 0;                       /* 至少容纳异常响应 */
    }
    fc = pdu[0];
    addr = modbus_get_be16(&pdu[1]);

    switch (fc) {
    case MODBUS_FC_READ_COILS:
    case MODBUS_FC_READ_DISCRETE_INPUTS:
    case MODBUS_FC_READ_HOLDING_REGS:
    case MODBUS_FC_READ_INPUT_REGS: {
        uint16_t count;
        uint16_t limit;
        uint32_t bytes;
        uint32_t i;

        if (pdu_len < 5) {
            return 0;
        }
        /* 请求 PDU 布局：[fc][addr(2)][qty(2)] */
        count = modbus_get_be16(&pdu[3]);
        /* 规范上限：线圈 2000 位 / 寄存器 125 个 */
        limit = ((fc == MODBUS_FC_READ_COILS) ||
                 (fc == MODBUS_FC_READ_DISCRETE_INPUTS)) ? 2000U : 125U;
        if (count == 0U || count > limit) {
            return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }

        if (fc == MODBUS_FC_READ_COILS ||
            fc == MODBUS_FC_READ_DISCRETE_INPUTS) {
            modbus_read_bits_fn rb = (fc == MODBUS_FC_READ_COILS)
                                         ? iface->read_coils
                                         : iface->read_discrete;

            if (rb == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            if (rb(addr, count, buf.bits, iface->user) != 0) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
            }
            bytes = modbus_bits_to_bytes(count);
            if (capacity < 2U + bytes) {
                return 0;
            }
            out[0] = fc;
            out[1] = (uint8_t)bytes;
            for (i = 0U; i < bytes; i++) {
                out[2U + i] = buf.bits[i];
            }
            return 2U + bytes;
        }

        {
            modbus_read_regs_fn rr = (fc == MODBUS_FC_READ_HOLDING_REGS)
                                         ? iface->read_holding
                                         : iface->read_input;

            if (rr == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            if (rr(addr, count, buf.regs, iface->user) != 0) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
            }
            bytes = (uint32_t)count * 2U;
            if (capacity < 2U + bytes) {
                return 0;
            }
            out[0] = fc;
            out[1] = (uint8_t)bytes;
            for (i = 0U; i < count; i++) {
                modbus_put_be16(&out[2U + i * 2U], buf.regs[i]);
            }
            return 2U + bytes;
        }
    }

    case MODBUS_FC_WRITE_SINGLE_COIL:
    case MODBUS_FC_WRITE_SINGLE_REG:
    {
        int ok;

        if (pdu_len < 5) {
            return 0;
        }
        if (pdu_len > capacity) {
            return 0;
        }
        if (fc == MODBUS_FC_WRITE_SINGLE_COIL) {
            uint8_t bit;
            uint16_t raw = modbus_get_be16(&pdu[3]);

            if (iface->write_coils == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            /* 规范：0xFF00 为 ON，0x0000 为 OFF，其它值非法 */
            if (raw != 0xFF00U && raw != 0x0000U) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            bit = (raw == 0xFF00U) ? 1U : 0U;
            ok = iface->write_coils(addr, &bit, 1, iface->user);
        } else {
            uint16_t reg;

            if (iface->write_regs == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            reg = modbus_get_be16(&pdu[3]);
            ok = iface->write_regs(addr, &reg, 1, iface->user);
        }
        if (ok != 0) {
            return slave_exception(fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        memcpy(out, pdu, pdu_len);   /* 写单点：响应回显请求 */
        return pdu_len;
    }

    case MODBUS_FC_WRITE_MULTI_COILS:
    case MODBUS_FC_WRITE_MULTI_REGS: {
        uint8_t byte_count;
        uint16_t qty2;
        const uint8_t *vals;
        int ok;

        if (pdu_len < 6) {
            return 0;
        }
        /* 多写 PDU 布局：[fc][addr(2)][qty(2)][byte_count][数据...] */
        qty2 = modbus_get_be16(&pdu[3]);
        byte_count = pdu[5];
        vals = &pdu[6];

        if (fc == MODBUS_FC_WRITE_MULTI_COILS) {
            /* 1968 = 246 字节 * 8，保证与响应缓冲容量一致；同时校验实际帧长 */
            if (qty2 == 0U || qty2 > 1968U ||
                byte_count != modbus_bits_to_bytes(qty2) ||
                pdu_len < 6U + (uint32_t)byte_count) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            if (iface->write_coils == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            ok = iface->write_coils(addr, vals, qty2, iface->user);
        } else {
            uint16_t count = (uint16_t)(byte_count / 2U);
            uint32_t i;

            /* 上限 123 与 regs[] 容量一致；并校验 byte_count 与帧长 */
            if (qty2 == 0U || qty2 > 123U || count != qty2 ||
                (byte_count & 1U) != 0U ||
                pdu_len < 6U + (uint32_t)byte_count) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            if (iface->write_regs == NULL) {
                return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            for (i = 0U; i < count; i++) {
                buf.regs[i] = modbus_get_be16(&vals[i * 2U]);
            }
            ok = iface->write_regs(addr, buf.regs, count, iface->user);
        }
        if (ok != 0) {
            return slave_exception(fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        if (capacity < 5U) {
            return 0;
        }
        out[0] = fc;
        modbus_put_be16(&out[1], addr);
        modbus_put_be16(&out[3], qty2);
        return 5;
    }

    default:
        return slave_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
    }
}

/*
 * 回调接口从站：处理一条完整请求 ADU 并生成响应 ADU。
 * 返回：0 成功；负值表示帧非法或地址不匹配（此时不应发送响应）。
 */
int modbus_server_process(uint8_t slave, const modbus_server_if_t *iface,
                          const uint8_t *adu, uint32_t len,
                          uint8_t *out, uint32_t capacity, uint32_t *out_len)
{
    uint8_t s;
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint32_t resp_len;
    int r;

    if (iface == NULL || adu == NULL || out == NULL || out_len == NULL) {
        return -1;
    }
    r = modbus_unframe_adu(&s, adu, len, &pdu, &pdu_len);
    if (r != 0) {
        return r;
    }
    if (s != slave) {
        return -1;   /* 不是本机地址，不回复 */
    }

    /* PDU 直接写在最终 RTU 帧的数据区：省掉临时缓冲与一次拷贝 */
    if (capacity < 1U + 2U + 2U) {
        return -1;                      /* 至少容纳异常响应 */
    }
    resp_len = slave_pdu(iface, pdu, pdu_len, out + 1U, capacity - 3U);
    if (resp_len == 0) {
        return -1;
    }

    {
        uint16_t crc;

        out[0] = slave;
        crc = modbus_crc16(out, 1U + resp_len);
        out[1U + resp_len] = (uint8_t)(crc & 0xFFU);
        out[2U + resp_len] = (uint8_t)(crc >> 8);
        *out_len = 1U + resp_len + 2U;
    }
    return 0;
}
