/*
 * modbus_server_registers.c - 从站寄存器/线圈映射表
 *
 * 只负责区间表的增删查与数据访问；请求解析/组帧在 modbus_server.c。
 */

#include "modbus_server_registers.h"

#include "modbus.h"

#include <string.h>

/* ============================== 映射表生命周期 ============================== */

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

void modbus_server_register_deinit(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    vec_deinit(&srv->ranges);
}

/* ============================== 区间注册 ============================== */

int modbus_server_register_range(modbus_server_t *srv, const modbus_reg_range_t *range)
{
    if (srv == NULL || range == NULL || range->qty == 0U ||
        (uint32_t)range->addr + range->qty > 0x10000U) {
        return MODBUS_ERR_PARAM;
    }
    if (vec_push(&srv->ranges, range) != 0) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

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

int modbus_server_set_callback(modbus_server_t *srv, modbus_reg_type_e type, uint16_t addr,
                               modbus_server_read_cb read_cb,
                               modbus_server_write_cb write_cb, void *user)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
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

int modbus_server_unregister_range(modbus_server_t *srv, modbus_reg_type_e type,
                                   uint16_t addr)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type == type && r->addr == addr) {
            (void)vec_remove(&srv->ranges, i, NULL);
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/* ============================== 内部接口 ============================== */

modbus_reg_range_t *modbus_server_range_find(modbus_server_t *srv,
                                             modbus_reg_type_e type,
                                             uint16_t addr, uint16_t qty)
{
    uint32_t i;

    if (srv == NULL || qty == 0U) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type != type || addr < r->addr) {
            continue;
        }
        if ((uint32_t)addr + qty > (uint32_t)r->addr + r->qty) {
            continue;
        }
        return r;
    }
    return NULL;
}

int modbus_server_range_read(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                             uint16_t *values)
{
    uint16_t i;

    if (range == NULL || values == NULL) {
        return -1;
    }
    if (range->read_cb != NULL) {
        return range->read_cb(addr, values, qty, range->user);
    }
    if (range->data != NULL) {
        for (i = 0U; i < qty; i++) {
            values[i] = range->data[(uint32_t)(addr - range->addr) + i];
        }
        return 0;
    }
    if (range->bits != NULL) {
        for (i = 0U; i < qty; i++) {
            values[i] = range->bits[(uint32_t)(addr - range->addr) + i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}

int modbus_server_range_write(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                              const uint16_t *values)
{
    uint16_t i;

    if (range == NULL || values == NULL) {
        return -1;
    }
    if (range->write_cb != NULL) {
        return range->write_cb(addr, values, qty, range->user);
    }
    if (range->data != NULL) {
        for (i = 0U; i < qty; i++) {
            range->data[(uint32_t)(addr - range->addr) + i] = values[i];
        }
        return 0;
    }
    if (range->bits != NULL) {
        for (i = 0U; i < qty; i++) {
            range->bits[(uint32_t)(addr - range->addr) + i] = values[i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}
