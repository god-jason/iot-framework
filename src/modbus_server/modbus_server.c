/*
 * Modbus 服务端（从站）：回调接口与寄存器映射表两种实现。
 *
 * 两种用法共用同一套解帧/组帧逻辑：
 *   1) modbus_server_process + modbus_server_if_t：由应用回调直接提供数据；
 *   2) modbus_server_poll + modbus_server_t：数据来自预先注册的地址区间，
 *      区间可映射到数组，也可绑定读写回调（回调优先）。
 *
 * 请求处理顺序：解帧 -> 地址过滤 -> 功能码分发 -> 数据访问 -> 组响应。
 * 参数错误、地址未映射等返回带 0x80 标志的异常响应；帧非法则不回复。
 * 广播地址 0：执行写操作但不产生响应（out_len = 0）。
 */
#include "modbus.h"

#include "config.h"
#include "hal_uart.h"
#include "log.h"
#include "ros.h"
#include "ros_mem.h"

#include <string.h>

/* ================= 从站（回调接口） ================= */

/*
 * 构造异常响应 PDU：[fc|0x80][异常码]。
 * 参数：fc 原功能码；code 异常码（MODBUS_EX_*）；pdu 输出缓冲（>= 2 字节）。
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
 * 参数：iface 数据访问接口；pdu/pdu_len 请求 PDU；out 响应缓冲；capacity 缓冲容量。
 * 返回：响应 PDU 长度；0 表示帧不完整、不应回复（也不返回异常）。
 * 说明：回调缺失返回 01，地址访问失败返回 02，数量/取值非法返回 03。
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
 * 参数：mode RTU/TCP；slave 本机地址；iface 数据访问接口；adu/len 请求帧；
 *       out/capacity 响应缓冲；out_len 输出响应长度。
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

/* ================= 从站：寄存器映射表 ================= */

/* 批量访问区间的分块大小，限制单次回调栈上数组的规模 */
#define MODBUS_MAP_CHUNK 32

/*
 * 初始化映射式从站：清空区间表与统计。
 * 参数：slave 从站对象；address 本机地址（0 表示广播，只处理不回复）；
 *       mode RTU/TCP。
 */
void modbus_server_register_init(modbus_server_t *slave, uint8_t address)
{
    if (slave == NULL) {
        return;
    }
    memset(slave, 0, sizeof(*slave));
    slave->address = address;
    (void)vec_init(&slave->ranges, sizeof(modbus_reg_range_t),
                   MODBUS_SERVER_MAX_RANGES);
}

/*
 * 追加一个地址区间（结构体按值拷贝）。
 * 参数：slave 从站；range 区间描述（qty 必须 > 0）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法或地址溢出 16 位空间；
 *       MODBUS_ERR_NO_MEMORY 内存不足。
 * 说明：不做重叠检查，查找时返回首个完全包含请求地址的区间。
 */
int modbus_server_register_range(modbus_server_t *slave, const modbus_reg_range_t *range)
{
    if (slave == NULL || range == NULL || range->qty == 0 ||
        (uint32_t)range->addr + range->qty > 0x10000u) {
        return MODBUS_ERR_PARAM;
    }
    if (vec_push(&slave->ranges, range) != 0) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

/*
 * 注册一段直接映射的寄存器/值数组。
 * 参数：slave 从站；addr 起始地址；data 数组首地址（长度 >= qty）；
 *       qty 数量；type 区间类型。
 * 返回：同 modbus_server_register_range。
 */
int modbus_server_map_regs(modbus_server_t *slave, uint16_t addr,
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
    return modbus_server_register_range(slave, &range);
}

/*
 * 注册一段直接映射的位数组（每字节存 0/1，每元素对应一个线圈/离散输入）。
 * 参数：slave 从站；addr 起始地址；bits 位数组（长度 >= qty）；qty 数量；
 *       type 区间类型（通常为 COIL 或 DISCRETE）。
 * 返回：同 modbus_server_register_range。
 */
int modbus_server_map_bits(modbus_server_t *slave, uint16_t addr,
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
    return modbus_server_register_range(slave, &range);
}

/*
 * 为已注册区间绑定读写回调（回调优先于 data/bits 直接映射）。
 * 参数：slave 从站；type 区间类型；addr 区间起始地址（需与注册时一致）；
 *       read_cb/write_cb 读写回调（可置 NULL 表示不提供）；user 回调上下文。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_RANGE 未找到区间。
 */
int modbus_server_set_callback(modbus_server_t *slave, modbus_reg_type_e type, uint16_t addr,
                              modbus_server_read_cb read_cb, modbus_server_write_cb write_cb,
                              void *user)
{
    uint32_t i;

    if (slave == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0; i < vec_size(&slave->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&slave->ranges, i);
        if (r->type == type && r->addr == addr) {
            r->read_cb = read_cb;
            r->write_cb = write_cb;
            r->user = user;
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/*
 * 注销一个区间：后续元素前移覆盖，区间数减一。
 * 参数：slave 从站；type 区间类型；addr 区间起始地址。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_RANGE 未找到区间。
 */
int modbus_server_unregister_range(modbus_server_t *slave, modbus_reg_type_e type,
                                  uint16_t addr)
{
    uint32_t i;

    if (slave == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0; i < vec_size(&slave->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&slave->ranges, i);
        if (r->type == type && r->addr == addr) {
            (void)vec_remove(&slave->ranges, i, NULL);
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/*
 * 查找能完整覆盖 [addr, addr+qty) 的区间。
 * 参数：slave 从站；type 区间类型；addr 请求起始地址；qty 请求数量。
 * 返回：命中的区间指针；未命中或 qty == 0 时返回 NULL。
 * 说明：地址必须整体落在单个区间内，不支持跨区间拼接访问。
 */
static modbus_reg_range_t *map_find_range(modbus_server_t *slave, modbus_reg_type_e type,
                                          uint16_t addr, uint16_t qty)
{
    uint32_t i;

    if (qty == 0) {
        return NULL;
    }
    for (i = 0; i < vec_size(&slave->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&slave->ranges, i);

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
 * 参数：r 命中区间；addr 起始地址；qty 数量；values 输出数组。
 * 返回：0 成功；-1 表示区间未配置任何数据源。
 * 优先级：read_cb > data > bits（bits 中的值转为 0/1）。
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
 * 参数：r 命中区间；addr 起始地址；qty 数量；values 待写值（线圈按非 0 置 1）。
 * 返回：0 成功；-1 表示区间未配置任何可写数据源。
 * 优先级：write_cb > data > bits。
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

/* 生成异常响应并累加异常计数，返回异常 PDU 长度（2）。 */
static uint32_t map_exception(modbus_server_t *slave, uint8_t fc, uint8_t code,
                              uint8_t *out)
{
    slave->exception_count++;
    return slave_exception(fc, code, out);
}

/*
 * 处理寄存器映射从站的请求 PDU。
 * 参数：slave 从站；pdu/pdu_len 请求 PDU；out/capacity 响应缓冲及容量。
 * 返回：响应 PDU 长度；0 表示帧不完整或响应缓冲不足（不回复）。
 * 说明：所有访问都会先按类型/地址查找区间，未命中返回异常码 02；
 *       读操作按块访问（位最多 256 个/块，寄存器 125 个），
 *       写操作按 MODBUS_MAP_CHUNK 分块，避免大请求占用过多栈空间。
 */
static uint32_t map_pdu(modbus_server_t *slave, const uint8_t *pdu, uint32_t pdu_len,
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
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(slave, type, addr, qty);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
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
                return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(slave, type, addr, qty);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        if (map_read_values(range, addr, qty, values) != 0) {
            return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(slave, MODBUS_REG_COIL, addr, 1);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        value = (raw == 0xFF00) ? 1U : 0U;
        if (map_write_values(range, addr, 1, &value) != 0) {
            return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
        range = map_find_range(slave, MODBUS_REG_HOLDING, addr, 1);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        if (map_write_values(range, addr, 1, &value) != 0) {
            return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(slave, MODBUS_REG_COIL, addr, qty);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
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
                return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        range = map_find_range(slave, MODBUS_REG_HOLDING, addr, qty);
        if (range == NULL) {
            return map_exception(slave, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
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
                return map_exception(slave, fc, MODBUS_EX_DEVICE_FAILURE, out);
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
        return map_exception(slave, fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
    }
}

/*
 * 映射式从站：处理一条请求 ADU 并生成响应 ADU。
 * 参数：slave 从站；in/in_len 请求帧；out/out_capacity 响应缓冲；
 *       out_len 输出响应长度（广播时为 0）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法或输出容量不足；
 *       MODBUS_ERR_FRAME 帧非法；MODBUS_ERR_RANGE 非本机地址（不回复）。
 */
int modbus_server_poll(modbus_server_t *slave, const uint8_t *in, uint32_t in_len,
                      uint8_t *out, uint32_t out_capacity, uint32_t *out_len)
{
    uint8_t addr;
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint32_t resp_len;
    int r;

    if (slave == NULL || in == NULL || out == NULL || out_len == NULL) {
        return MODBUS_ERR_PARAM;
    }
    r = modbus_unframe_adu(&addr, in, in_len, &pdu, &pdu_len);
    if (r != 0) {
        return MODBUS_ERR_FRAME;
    }
    if (slave->address != 0 && addr != slave->address) {
        return MODBUS_ERR_RANGE;       /* 非本机地址，不回复 */
    }

    slave->request_count++;
    if (out_capacity < 1U + 2U + 2U) {
        return MODBUS_ERR_PARAM;
    }
    /* PDU 直接写在最终 RTU 帧的数据区，省掉临时缓冲与一次拷贝 */
    resp_len = map_pdu(slave, pdu, pdu_len, out + 1U, out_capacity - 3U);
    if (resp_len == 0) {
        return MODBUS_ERR_FRAME;
    }

    if (slave->address == 0) {         /* 广播：处理但不回复 */
        *out_len = 0;
        return 0;
    }

    {
        uint16_t crc;

        out[0] = slave->address;
        crc = modbus_crc16(out, 1U + resp_len);
        out[1U + resp_len] = (uint8_t)(crc & 0xFFU);
        out[2U + resp_len] = (uint8_t)(crc >> 8);
        *out_len = 1U + resp_len + 2U;
    }
    return 0;
}

/* ============================== 流式从站 ============================== */

/*
 * 流式从站：读一帧请求 -> modbus_server_process -> 写回响应。
 * 参数：io 字节流；slave 从站地址；iface 数据访问接口；
 *       timeout_ms 等待请求的超时；gap_ms RTU 帧间隔（3.5T）。
 * 返回：0 成功（已回复）；MODBUS_ERR_PARAM 参数非法；
 *       MODBUS_ERR_TRANSPORT 收发失败；MODBUS_ERR_FRAME 请求帧非法（不回复）。
 */
int modbus_server_serve(stream_t *io, uint8_t slave,
                       const modbus_server_if_t *iface,
                       uint32_t timeout_ms, uint32_t gap_ms)
{
    uint8_t adu[MODBUS_RTU_MAX_ADU];
    uint8_t rsp[MODBUS_RTU_MAX_ADU];
    uint32_t adu_len = 0U;
    uint32_t rsp_len = 0U;
    int r;

    if (io == NULL || iface == NULL) {
        return MODBUS_ERR_PARAM;
    }

    /* 1) 读一帧请求 */
    r = modbus_read_frame(io, adu, sizeof(adu), &adu_len,
                          timeout_ms, gap_ms);
    if (r != 0) {
        return r;
    }

    /* 2) 处理（非法帧不回复） */
    r = modbus_server_process(slave, iface, adu, adu_len,
                             rsp, sizeof(rsp), &rsp_len);
    if (r != 0) {
        return MODBUS_ERR_FRAME;
    }
    if (rsp_len == 0U) {
        return 0;                       /* 无需回复 */
    }

    /* 3) 写回响应 */
    if (modbus_write_frame(io, rsp, rsp_len) < 0) {
        return MODBUS_ERR_TRANSPORT;
    }
    return 0;
}

/* ============================== 从站服务 ============================== */

typedef struct {
    hal_uart_t uart;
    bool       uart_ready;
    bool       cfg_ready;
    modbus_server_cfg_t cfg;

    const modbus_server_if_t *iface;
    ros_task_t *task;
    volatile bool stop;

    uint8_t rbuf[MODBUS_SERVER_RX_MAX];
    uint8_t tbuf[MODBUS_RTU_MAX_ADU];
} modbus_server_svc_t;

static modbus_server_svc_t s_svc;

/* 注册配置类型（静态项保证重复调用幂等） */
int modbus_server_cfg_register(void)
{
    static const config_item_t item = {
        MODBUS_SERVER_CFG_KEY, "modbus_server_cfg_t",
        (uint16_t)MODBUS_SERVER_CFG_REG_ADDR,
        (uint16_t)sizeof(modbus_server_cfg_t),
        modbus_server_cfg_t_to_json_stream,
        modbus_server_cfg_t_from_json_stream,
        modbus_server_cfg_t_flatten,
        modbus_server_cfg_t_unflatten
    };

    return config_register(&item);
}

/* 读取配置并做取值钳制；无记录时使用字段表默认值 */
static int svc_load_config(void)
{
    modbus_server_cfg_t local;
    modbus_server_cfg_t *cc =
        (modbus_server_cfg_t *)config_load(MODBUS_SERVER_CFG_KEY);

    if (cc == NULL) {
        memset(&local, 0, sizeof(local));
        STRUCT_DEFAULTS(modbus_server_cfg_t, &local);
        cc = &local;
    }
    s_svc.cfg = *cc;
    if (cc != &local) {
        ros_mem_free(cc);
    }

    if (s_svc.cfg.baudrate == 0U) {
        s_svc.cfg.baudrate = 9600U;
    }
    if (s_svc.cfg.parity > MODBUS_SERVER_PARITY_ODD) {
        s_svc.cfg.parity = MODBUS_SERVER_PARITY_NONE;
    }
    if (s_svc.cfg.word_length != MODBUS_SERVER_WORDLEN_9) {
        s_svc.cfg.word_length = MODBUS_SERVER_WORDLEN_8;
    }
    if (s_svc.cfg.stop_bits != MODBUS_SERVER_STOP_2) {
        s_svc.cfg.stop_bits = MODBUS_SERVER_STOP_1;
    }
    if (s_svc.cfg.address > MODBUS_SERVER_ADDR_MAX) {
        s_svc.cfg.address = MODBUS_SERVER_ADDR_MIN;
    }
    if (s_svc.cfg.timeout_ms == 0U) {
        s_svc.cfg.timeout_ms = 500U;
    }
    if (s_svc.cfg.silent_ms == 0U) {
        s_svc.cfg.silent_ms = MODBUS_RTU_GAP_MS;
    }

    s_svc.cfg_ready = true;
    return 0;
}

/* 按配置打开串口 */
static int svc_open_uart(void)
{
    hal_uart_config_t hw;

    memset(&hw, 0, sizeof(hw));
    hw.id = s_svc.cfg.uart;
    hw.baudrate = s_svc.cfg.baudrate;
    hw.word_length = (s_svc.cfg.word_length == MODBUS_SERVER_WORDLEN_9)
                         ? HAL_UART_WORD_9BIT
                         : HAL_UART_WORD_8BIT;
    hw.parity = (s_svc.cfg.parity == MODBUS_SERVER_PARITY_EVEN)
                    ? HAL_UART_PARITY_EVEN
                    : ((s_svc.cfg.parity == MODBUS_SERVER_PARITY_ODD)
                           ? HAL_UART_PARITY_ODD
                           : HAL_UART_PARITY_NONE);
    hw.stop_bits = (s_svc.cfg.stop_bits == MODBUS_SERVER_STOP_2)
                       ? HAL_UART_STOP_2
                       : HAL_UART_STOP_1;
    hw.flow_control = HAL_UART_FLOW_NONE;
    hw.mode = HAL_UART_MODE_TX_RX;

    if (hal_uart_init(&s_svc.uart, &hw) != HAL_OK) {
        return -1;
    }
    s_svc.uart_ready = true;
    return 0;
}

/* 接收任务：收字节 -> 帧间静默组帧 -> 处理 -> 回复 */
static void svc_task(void *arg)
{
    uint32_t len = 0U;
    uint32_t last_ms = 0U;

    (void)arg;
    while (!s_svc.stop) {
        uint8_t ch;
        bool got = false;

        while (hal_uart_receive(&s_svc.uart, &ch, 1U, 0U) > 0) {
            got = true;
            if (len < sizeof(s_svc.rbuf)) {
                s_svc.rbuf[len++] = ch;
            } else {
                /* 超长帧：丢弃当前内容，重新组帧 */
                len = 0U;
                s_svc.rbuf[len++] = ch;
            }
            last_ms = ros_tick_get();
        }

        if (len > 0U && (ros_tick_get() - last_ms) >= s_svc.cfg.silent_ms) {
            uint32_t out_len = 0U;

            if (modbus_server_process(s_svc.cfg.address, s_svc.iface,
                                      s_svc.rbuf, len, s_svc.tbuf,
                                      sizeof(s_svc.tbuf), &out_len) == 0 &&
                out_len > 0U) {
                (void)hal_uart_transmit(&s_svc.uart, s_svc.tbuf, out_len,
                                        s_svc.cfg.timeout_ms);
            }
            len = 0U;
        }
        if (!got) {
            ros_sleep_ms(1U);
        }
    }
    ros_task_exit();
}

int modbus_server_init(void)
{
    if (s_svc.uart_ready) {
        return 0;                           /* 已初始化 */
    }
    if (modbus_server_cfg_register() != CONFIG_OK) {
        return MODBUS_ERR_PARAM;
    }
    if (svc_load_config() != 0) {
        return MODBUS_ERR_PARAM;
    }
    if (svc_open_uart() != 0) {
        return MODBUS_ERR_TRANSPORT;
    }
    LOG_I("modbus", "server ready: uart%u addr=%u %lu%u%u%u",
          (unsigned)s_svc.cfg.uart, (unsigned)s_svc.cfg.address,
          (unsigned long)s_svc.cfg.baudrate, (unsigned)s_svc.cfg.word_length,
          (unsigned)s_svc.cfg.parity, (unsigned)s_svc.cfg.stop_bits);
    return 0;
}

int modbus_server_start(const modbus_server_if_t *iface)
{
    if (iface == NULL || !s_svc.cfg_ready || !s_svc.uart_ready) {
        return MODBUS_ERR_PARAM;
    }
    if (s_svc.task != NULL) {
        return 0;                           /* 已在运行 */
    }
    s_svc.iface = iface;
    s_svc.stop = false;
    s_svc.task = ros_task_create_dynamic("modbus-srv", MODBUS_SERVER_TASK_PRIO,
                                         svc_task, NULL,
                                         MODBUS_SERVER_TASK_STACK);
    if (s_svc.task == NULL) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

void modbus_server_stop(void)
{
    uint32_t i;

    if (s_svc.task != NULL) {
        s_svc.stop = true;
        for (i = 0U; i < 100U; i++) {
            if (s_svc.task->state == ROS_TASK_TERMINATED) {
                break;
            }
            ros_sleep_ms(5U);
        }
        if (ros_task_destroy(s_svc.task) != ROS_OK) {
            LOG_E("modbus", "server task stop failed");
            return;                         /* 保留串口与句柄，稍后重试 */
        }
        s_svc.task = NULL;
    }
    if (s_svc.uart_ready) {
        (void)hal_uart_deinit(&s_svc.uart);
        s_svc.uart_ready = false;
    }
}

void modbus_server_deinit(void)
{
    modbus_server_stop();
    s_svc.cfg_ready = false;
    s_svc.iface = NULL;
}

bool modbus_server_running(void)
{
    return (s_svc.task != NULL);
}

const modbus_server_cfg_t *modbus_server_config(void)
{
    return s_svc.cfg_ready ? &s_svc.cfg : NULL;
}

void modbus_server_set_address(uint8_t address)
{
    if (address <= MODBUS_SERVER_ADDR_MAX) {
        s_svc.cfg.address = address;
    }
}
