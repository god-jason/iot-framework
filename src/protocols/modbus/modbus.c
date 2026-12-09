/*
 * Modbus RTU 公共帧工具。
 * 帧格式：RTU: [slave][PDU][crc16_le]
 * 线圈位按字节打包（低 bit 在前），寄存器按大端 uint16。
 *
 * 本文件只负责“字节层”的组帧/解帧与请求构造，不涉及链路收发
 * （收发由主站 transport 回调或从站上层完成）。
 */
#include "modbus.h"
#include "crc16.h"

#include <string.h>

/* 计算 Modbus CRC16（委托给通用 CRC 模块）。 */
uint16_t modbus_crc16(const uint8_t *data, uint32_t len)
{
    return crc16_modbus(data, len);
}

/* ================= 基础编解码 ================= */

/* 位数量换算字节数：ceil(qty/8)，用 +7 再整除实现向上取整。 */
uint32_t modbus_bits_to_bytes(uint16_t qty)
{
    return ((uint32_t)qty + 7U) / 8U;
}

/* ================= RTU 解帧 ================= */

/*
 * 校验并拆解 RTU ADU，输出从站地址与 PDU 视图（指向入参缓冲区内部，不拷贝）。
 * 返回：0 成功；-1 表示帧非法（长度不足或 CRC 校验失败）。
 */
int modbus_unframe_adu(uint8_t *slave, const uint8_t *adu, uint32_t len,
                       const uint8_t **pdu, uint32_t *pdu_len)
{
    uint16_t crc, calc;

    if (adu == NULL || len < 4U) {
        return -1;
    }
    crc = (uint16_t)(adu[len - 1U] << 8) | adu[len - 2U];
    calc = modbus_crc16(adu, len - 2U);
    if (crc != calc) {
        return -1;
    }
    *slave = adu[0];
    *pdu = &adu[1];
    *pdu_len = len - 3U;
    return 0;
}

/*
 * 按功能码构造请求 ADU（不含事务处理）。
 * 参数：slave 从站地址；fc 功能码；addr 起始地址；qty 数量；
 *       data/data_len 写入数据（读功能码可传 NULL/0）；out/capacity 输出缓冲；
 *       out_len 输出 ADU 长度。
 * 返回：0 成功；-1 参数非法（功能码不支持、数量超限、写入数据长度不符
 *       或输出容量不足）。
 * 数量上限遵循 Modbus 规范：读线圈/离散输入 2000，读寄存器 125，
 * 写多线圈 1968，写多寄存器 123。
 */
int modbus_build_request(uint8_t slave, uint8_t fc,
                         uint16_t addr, uint16_t qty,
                         const uint8_t *data, uint16_t data_len,
                         uint8_t *out, uint32_t capacity, uint32_t *out_len)
{
    uint8_t *pdu;
    uint32_t pdu_len = 0U;
    uint32_t total;
    uint16_t crc;

    if (out == NULL || out_len == NULL || capacity < 8U) {
        return -1;                      /* 至少容纳 addr + 5B PDU + CRC */
    }
    pdu = &out[1];                      /* 地址之后直接构造 PDU，省临时缓冲 */

    switch (fc) {
    /* 读类：PDU = [fc][addr(2)][qty(2)] */
    case MODBUS_FC_READ_COILS:
    case MODBUS_FC_READ_DISCRETE_INPUTS:
    case MODBUS_FC_READ_HOLDING_REGS:
    case MODBUS_FC_READ_INPUT_REGS:
        if (qty == 0U || qty > ((fc <= 2U) ? 2000U : 125U)) {
            return -1;
        }
        pdu[0] = fc;
        modbus_put_be16(&pdu[1], addr);
        modbus_put_be16(&pdu[3], qty);
        pdu_len = 5U;
        break;

    /* 写单线圈：0xFF00 表示 ON，0x0000 表示 OFF */
    case MODBUS_FC_WRITE_SINGLE_COIL:
        pdu[0] = fc;
        modbus_put_be16(&pdu[1], addr);
        modbus_put_be16(&pdu[3],
                        (data != NULL && data_len > 0U && data[0] != 0U)
                            ? 0xFF00U : 0x0000U);
        pdu_len = 5U;
        break;

    /* 写单寄存器：数据 2 字节大端，缺省补 0 */
    case MODBUS_FC_WRITE_SINGLE_REG:
        pdu[0] = fc;
        modbus_put_be16(&pdu[1], addr);
        if (data != NULL && data_len >= 2U) {
            pdu[3] = data[0];
            pdu[4] = data[1];
        } else {
            pdu[3] = 0;
            pdu[4] = 0;
        }
        pdu_len = 5U;
        break;

    /* 写多线圈：PDU = [fc][addr][qty][byte_count][打包位数据] */
    case MODBUS_FC_WRITE_MULTI_COILS:
        if (qty == 0U || qty > 1968U || data == NULL ||
            data_len != modbus_bits_to_bytes(qty) ||
            (uint32_t)data_len + 9U > capacity) {
            return -1;
        }
        pdu[0] = fc;
        modbus_put_be16(&pdu[1], addr);
        modbus_put_be16(&pdu[3], qty);
        pdu[5] = (uint8_t)data_len;
        memcpy(&pdu[6], data, data_len);
        pdu_len = 6U + data_len;
        break;

    /* 写多寄存器：PDU = [fc][addr][qty][byte_count][大端寄存器数据] */
    case MODBUS_FC_WRITE_MULTI_REGS:
        if (qty == 0U || qty > 123U || data == NULL ||
            data_len != qty * 2U ||
            (uint32_t)data_len + 9U > capacity) {
            return -1;
        }
        pdu[0] = fc;
        modbus_put_be16(&pdu[1], addr);
        modbus_put_be16(&pdu[3], qty);
        pdu[5] = (uint8_t)data_len;
        memcpy(&pdu[6], data, data_len);
        pdu_len = 6U + data_len;
        break;

    default:
        return -1;
    }

    /* 统一加上 RTU 的地址/CRC */
    total = 1U + pdu_len + 2U;
    if (total > capacity) {
        return -1;
    }
    out[0] = slave;
    crc = modbus_crc16(out, 1U + pdu_len);
    out[1U + pdu_len] = (uint8_t)(crc & 0xFFU);
    out[2U + pdu_len] = (uint8_t)(crc >> 8);
    *out_len = total;
    return 0;
}
