/*
 * modbus_server_regs.c - 从站寄存器映射表与请求处理
 *
 * 数据来自预先注册的地址区间：区间可映射到数组，也可绑定读写回调
 * （回调优先）。单例服务与手动实例共用本文件的实现。
 */

#include "modbus_server_regs.h"

#include "modbus.h"

#include <string.h>

/* 批量访问区间的分块大小，限制单次回调栈上数组的规模 */
#define MODBUS_MAP_CHUNK 32

/*
 * 初始化映射式从站：清空区间表与统计。
 * 参数：srv 从站对象；address 本机地址（0 表示广播，只处理不回复）。
 */
void modbus_server_register_init(modbus_server_t *srv, uint8_t address)
{
    if (srv == NULL) {
        return;
    }
    memset(srv, 0, sizeof(*srv));
    srv->address = address;
    srv->gap_ms = MODBUS_RTU_GAP_MS;
    (void)vec_init(&srv->ranges, sizeof(modbus_reg_range_t),
                   MODBUS_SERVER_MAX_RANGES);
}

/* 释放区间表内存（不释放 srv 本身） */
void modbus_server_register_deinit(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    vec_deinit(&srv->ranges);
}

/*
 * 追加一个地址区间（结构体按值拷贝）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法或地址溢出 16 位空间；
 *       MODBUS_ERR_NO_MEMORY 内存不足。
 * 说明：不做重叠检查，查找时返回首个完全包含请求地址的区间。
 */
int modbus_server_register_range(modbus_server_t *srv, const modbus_reg_range_t *range)
{
    if (srv == NULL || range == NULL || range->qty == 0 ||
        (uint32_t)range->addr + range->qty > 0x10000u) {
        return MODBUS_ERR_PARAM;
    }
    if (vec_push(&srv->ranges, range) != 0) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

/* 注册一段直接映射的寄存器/值数组 */
int modbus_server_map_regs(modbus_server_t *srv, uint16_t addr,
                           uint16_t *data, uint16_t qty, modbus_reg_type_e type)
{
    modbus_reg_range_t range;

    if (data == NULL) {
        return MODBUS_ERR_PARAM;
    }
    memset(&range, 0, sizeof(range));
    range.type = type;
    range.addr = addr;
    range.qty = qty;
    range.data = data;
    return modbus_server_register_range(srv, &range);
}

/* 注册一段直接映射的位数组（每字节存 0/1） */
int modbus_server_map_bits(modbus_server_t *srv, uint16_t addr,
                           uint8_t *bits, uint16_t qty, modbus_reg_type_e type)
{
    modbus_reg_range_t range;

    if (bits == NULL) {
        return MODBUS_ERR_PARAM;
    }
    memset(&range, 0, sizeof(range));
    range.type = type;
    range.addr = addr;
    range.qty = qty;
    range.bits = bits;
    return modbus_server_register_range(srv, &range);
}

/* 为已注册区间绑定读写回调（回调优先于 data/bits 直接映射） */
int modbus_server_set_callback(modbus_server_t *srv, modbus_reg_type_e type, uint16_t addr,
                               modbus_server_read_cb read_cb, modbus_server_write_cb write_cb,
                               void *user)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);
        if (r->type == type && r->addr == addr) {
            r->read_cb = read_cb;
            r->write_cb = write_cb;
            r->user = user;
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/* 注销一个区间：后续元素前移覆盖，区间数减一 */
int modbus_server_unregister_range(modbus_server_t *srv, modbus_reg_type_e type,
                                   uint16_t addr)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);
        if (r->type == type && r->addr == addr) {
            (void)vec_remove(&srv->ranges, i, NULL);
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

void modbus_server_set_address(modbus_server_t *srv, uint8_t address)
{
    if (srv != NULL && address <= 247U) {
        srv->address = address;
    }
}

uint8_t modbus_server_address(const modbus_server_t *srv)
{
    return (srv != NULL) ? srv->address : 0U;
}

/*
 * 查找能完整覆盖 [addr, addr+qty) 的区间。
 * 返回：命中的区间指针；未命中或 qty == 0 时返回 NULL。
 */
static modbus_reg_range_t *map_find_range(modbus_server_t *srv, modbus_reg_type_e type,
                                          uint16_t addr, uint16_t qty)
{
    uint32_t i;

    if (qty == 0) {
        return NULL;
    }
    for (i = 0; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type != type) {
            continue;
        }
        if (addr < r->addr) {
            continue;
        }
        if ((uint32_t)addr + qty > (uint32_t)r->addr + r->qty) {
            continue;
        }
        return r;
    }
    return NULL;
}

/*
 * 从区间读取 qty 个值到 values。
 * 优先级：read_cb > data > bits（bits 中的值转为 0/1）。
 * 返回：0 成功；-1 表示区间未配置任何数据源。
 */
static int map_read_values(modbus_reg_range_t *r, uint16_t addr, uint16_t qty,
                           uint16_t *values)
{
    uint16_t i;

    if (r->read_cb != NULL) {
        return r->read_cb(addr, values, qty, r->user);
    }
    if (r->data != NULL) {
        for (i = 0; i < qty; i++) {
            values[i] = r->data[(uint32_t)(addr - r->addr) + i];
        }
        return 0;
    }
    if (r->bits != NULL) {
        for (i = 0; i < qty; i++) {
            values[i] = r->bits[(uint32_t)(addr - r->addr) + i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}

/*
 * 将 qty 个值写入区间。
 * 优先级：write_cb > data > bits（线圈按非 0 置 1）。
 * 返回：0 成功；-1 表示区间未配置任何可写数据源。
 */
static int map_write_values(modbus_reg_range_t *r, uint16_t addr, uint16_t qty,
                            const uint16_t *values)
{
    uint16_t i;

    if (r->write_cb != NULL) {
        return r->write_cb(addr, values, qty, r->user);
    }
    if (r->data != NULL) {
        for (i = 0; i < qty; i++) {
            r->data[(uint32_t)(addr - r->addr) + i] = values[i];
        }
        return 0;
    }
    if (r->bits != NULL) {
        for (i = 0; i < qty; i++) {
            r->bits[(uint32_t)(addr - r->addr) + i] = values[i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}

/* 生成异常响应并累加异常计数，返回异常 PDU 长度（2） */
static uint32_t map_exception(modbus_server_t *srv, uint8_t fc, uint8_t code,
                              uint8_t *out)
{
    srv->exception_count++;
    out[0] = (uint8_t)(fc | 0x80);
    out[1] = code;
    return 2;
}

/*
 * 处理寄存器映射从站的请求 PDU。
 * 返回：响应 PDU 长度；0 表示帧不完整或响应缓冲不足（不回复）。
 */
static uint32_t map_pdu(modbus_server_t *srv, const uint8_t *pdu, uint32_t pdu_len,
                        uint8_t *out, uint32_t capacity)
{
    uint8_t fc;
    uint16_t addr;
    modbus_reg_range_t *range;

    if (pdu_len < 2) {
        return 0;
    }
    if (capacity < 2U) {
        return 0;                       /* 至少容纳异常响应 */
    }
    fc = pdu[0];
    addr = modbus_get_be16(&pdu[1]);

    switch (fc) {
    case MODBUS_FC_READ_COILS:
    case MODBUS_FC_READ_DISCRETE_INPUTS: {
        uint16_t qty;
        uint16_t done = 0;
        uint32_t bytes;
        modbus_reg_type_e type = (fc == MODBUS_FC_READ_COILS)
                                 ? MODBUS_REG_COIL : MODBUS_REG_DISCRETE;

        if (pdu_len < 5) {
            return 0;
        }
        qty = modbus_get_be16(&pdu[3]);
        if (qty == 0 || qty > 2000) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(srv, type, addr, qty);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        bytes = modbus_bits_to_bytes(qty);
        if (capacity < 2u + bytes) {
            return 0;
        }
        out[0] = fc;
        out[1] = (uint8_t)bytes;
        memset(&out[2], 0, bytes);
        while (done < qty) {
            uint16_t chunk = (uint16_t)((qty - done) > 64
                                        ? 64 : (qty - done));
            uint16_t i;
            uint16_t values[64];

            if (map_read_values(range, (uint16_t)(addr + done), chunk,
                                values) != 0) {
                return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
            }
            /* 按位打包写入响应：bit 序号 done+i，字节内低位优先 */
            for (i = 0; i < chunk; i++) {
                if (values[i] & 1U) {
                    uint16_t bit = (uint16_t)(done + i);

                    out[2 + (bit >> 3)] |= (uint8_t)(1U << (bit & 7));
                }
            }
            done = (uint16_t)(done + chunk);
        }
        return 2u + bytes;
    }

    case MODBUS_FC_READ_HOLDING_REGS:
    case MODBUS_FC_READ_INPUT_REGS: {
        uint16_t qty;
        uint16_t i;
        uint16_t values[125];
        modbus_reg_type_e type = (fc == MODBUS_FC_READ_HOLDING_REGS)
                                 ? MODBUS_REG_HOLDING : MODBUS_REG_INPUT;

        if (pdu_len < 5) {
            return 0;
        }
        qty = modbus_get_be16(&pdu[3]);
        if (qty == 0 || qty > 125) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(srv, type, addr, qty);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        if (map_read_values(range, addr, qty, values) != 0) {
            return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        if (capacity < 2u + (uint32_t)qty * 2u) {
            return 0;
        }
        out[0] = fc;
        out[1] = (uint8_t)(qty * 2);
        for (i = 0; i < qty; i++) {
            modbus_put_be16(&out[2 + (uint32_t)i * 2], values[i]);
        }
        return 2u + (uint32_t)qty * 2u;
    }

    case MODBUS_FC_WRITE_SINGLE_COIL: {
        uint16_t raw;
        uint16_t value;

        if (pdu_len < 5) {
            return 0;
        }
        raw = modbus_get_be16(&pdu[3]);
        if (raw != 0xFF00 && raw != 0x0000) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(srv, MODBUS_REG_COIL, addr, 1);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        value = (raw == 0xFF00) ? 1U : 0U;
        if (map_write_values(range, addr, 1, &value) != 0) {
            return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        if (capacity < 5U) {
            return 0;
        }
        memcpy(out, pdu, 5);
        return 5;
    }

    case MODBUS_FC_WRITE_SINGLE_REG: {
        uint16_t value;

        if (pdu_len < 5) {
            return 0;
        }
        value = modbus_get_be16(&pdu[3]);
        range = map_find_range(srv, MODBUS_REG_HOLDING, addr, 1);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        if (map_write_values(range, addr, 1, &value) != 0) {
            return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        if (capacity < 5U) {
            return 0;
        }
        memcpy(out, pdu, 5);
        return 5;
    }

    case MODBUS_FC_WRITE_MULTI_COILS: {
        uint16_t qty;
        uint8_t byte_count;
        const uint8_t *vals;
        uint16_t done = 0;

        if (pdu_len < 6) {
            return 0;
        }
        qty = modbus_get_be16(&pdu[3]);
        byte_count = pdu[5];
        if (qty == 0 || qty > 1968 ||
            byte_count != modbus_bits_to_bytes(qty) ||
            pdu_len < 6u + byte_count) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(srv, MODBUS_REG_COIL, addr, qty);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        vals = &pdu[6];
        while (done < qty) {
            uint16_t chunk = (uint16_t)((qty - done) > MODBUS_MAP_CHUNK
                                        ? MODBUS_MAP_CHUNK : (qty - done));
            uint16_t i;
            uint16_t values[MODBUS_MAP_CHUNK];

            for (i = 0; i < chunk; i++) {
                uint16_t bit = (uint16_t)(done + i);

                values[i] = (vals[bit >> 3] >> (bit & 7)) & 1U;
            }
            if (map_write_values(range, (uint16_t)(addr + done), chunk,
                                 values) != 0) {
                return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
            }
            done = (uint16_t)(done + chunk);
        }
        if (capacity < 5U) {
            return 0;
        }
        out[0] = fc;
        modbus_put_be16(&out[1], addr);
        modbus_put_be16(&out[3], qty);
        return 5;
    }

    case MODBUS_FC_WRITE_MULTI_REGS: {
        uint16_t qty;
        uint8_t byte_count;
        const uint8_t *vals;
        uint16_t done = 0;

        if (pdu_len < 6) {
            return 0;
        }
        qty = modbus_get_be16(&pdu[3]);
        byte_count = pdu[5];
        if (qty == 0 || qty > 123 ||
            byte_count != (uint8_t)(qty * 2) ||
            pdu_len < 6u + byte_count) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(srv, MODBUS_REG_HOLDING, addr, qty);
        if (range == NULL) {
            return map_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        vals = &pdu[6];
        while (done < qty) {
            uint16_t chunk = (uint16_t)((qty - done) > MODBUS_MAP_CHUNK
                                        ? MODBUS_MAP_CHUNK : (qty - done));
            uint16_t i;
            uint16_t values[MODBUS_MAP_CHUNK];

            for (i = 0; i < chunk; i++) {
                values[i] = modbus_get_be16(&vals[(uint32_t)(done + i) * 2]);
            }
            if (map_write_values(range, (uint16_t)(addr + done), chunk,
                                 values) != 0) {
                return map_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
            }
            done = (uint16_t)(done + chunk);
        }
        if (capacity < 5U) {
            return 0;
        }
        out[0] = fc;
        modbus_put_be16(&out[1], addr);
        modbus_put_be16(&out[3], qty);
        return 5;
    }

    default:
        return map_exception(srv, fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
    }
}

/*
 * 映射式从站：处理一条请求 ADU 并生成响应 ADU。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法或输出容量不足；
 *       MODBUS_ERR_FRAME 帧非法；MODBUS_ERR_RANGE 非本机地址（不回复）。
 */
int modbus_server_poll(modbus_server_t *srv, const uint8_t *in, uint32_t in_len,
                       uint8_t *out, uint32_t out_capacity, uint32_t *out_len)
{
    uint8_t addr;
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint32_t resp_len;
    int r;

    if (srv == NULL || in == NULL || out == NULL || out_len == NULL) {
        return MODBUS_ERR_PARAM;
    }
    r = modbus_unframe_adu(&addr, in, in_len, &pdu, &pdu_len);
    if (r != 0) {
        return MODBUS_ERR_FRAME;
    }
    if (srv->address != 0 && addr != srv->address) {
        return MODBUS_ERR_RANGE;       /* 非本机地址，不回复 */
    }

    srv->request_count++;
    if (out_capacity < 1U + 2U + 2U) {
        return MODBUS_ERR_PARAM;
    }
    /* PDU 直接写在最终 RTU 帧的数据区，省掉临时缓冲与一次拷贝 */
    resp_len = map_pdu(srv, pdu, pdu_len, out + 1U, out_capacity - 3U);
    if (resp_len == 0) {
        return MODBUS_ERR_FRAME;
    }

    if (srv->address == 0) {         /* 广播：处理但不回复 */
        *out_len = 0;
        return 0;
    }

    {
        uint16_t crc;

        out[0] = srv->address;
        crc = modbus_crc16(out, 1U + resp_len);
        out[1U + resp_len] = (uint8_t)(crc & 0xFFU);
        out[2U + resp_len] = (uint8_t)(crc >> 8);
        *out_len = 1U + resp_len + 2U;
    }
    return 0;
}
