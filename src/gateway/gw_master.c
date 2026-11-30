/*
 * gw_master.c - 主站管理（链路 + 设备集合 + Modbus 收发）
 *
 * 全局主站表用 vec_t 动态存放（元素为 gw_master_t*）；
 * 每条主站一个 modbus_master_t，transport 走 gw_link 的字节流。
 */

#include "gw_master.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "modbus.h"

#include <string.h>

static vec_t s_masters;                   /* gw_master_t* */
static bool  s_ready;

static void masters_ensure(void)
{
    if (!s_ready) {
        (void)vec_init(&s_masters, sizeof(gw_master_t *), 2U);
        s_ready = true;
    }
}

/* ============================== 表访问 ============================== */

uint32_t gw_master_count(void)
{
    masters_ensure();
    return vec_size(&s_masters);
}

gw_master_t *gw_master_at(uint32_t index)
{
    gw_master_t **pp = (gw_master_t **)vec_at(&s_masters, index);

    return (pp != NULL) ? *pp : NULL;
}

gw_master_t *gw_master_find(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);

        if (m != NULL && strcmp(m->id, id) == 0) {
            return m;
        }
    }
    return NULL;
}

/* ============================== Modbus 传输 ============================== */

static int master_transport(void *ctx, const uint8_t *tx, uint32_t tx_len,
                            uint8_t *rx, uint32_t rx_capacity,
                            uint32_t *rx_len, uint32_t timeout_ms)
{
    gw_link_t *l = (gw_link_t *)ctx;

    if (l == NULL || !l->opened) {
        return -1;
    }
    if (gw_link_write(l, tx, tx_len) != (int)tx_len) {
        return -1;
    }
    return gw_link_read_frame(l, rx, rx_capacity, rx_len, timeout_ms);
}

/* ============================== 增删 ============================== */

gw_master_t *gw_master_add(const var_t *obj)
{
    gw_master_t *m;
    int rc;

    masters_ensure();
    if (obj == NULL) {
        return NULL;
    }
    if (vec_size(&s_masters) >= GW_MAX_LINKS) {
        return NULL;
    }
    m = (gw_master_t *)ros_mem_calloc(1U, sizeof(gw_master_t));
    if (m == NULL) {
        return NULL;
    }
    rc = gw_link_parse(&m->link, obj);
    if (rc != GW_OK) {
        ros_mem_free(m);
        return NULL;
    }
    m->link.index = (uint8_t)vec_size(&s_masters);
    if (vec_init(&m->devs, sizeof(gw_dev_t), 4U) != 0) {
        ros_mem_free(m);
        return NULL;
    }
    (void)modbus_master_init(&m->mb,
                             (m->link.kind == GW_LINK_RTU) ? MODBUS_RTU
                                                           : MODBUS_TCP,
                             1U, master_transport, &m->link,
                             m->link.timeout_ms);
    if (vec_push(&s_masters, &m) != 0) {
        vec_deinit(&m->devs);
        ros_mem_free(m);
        return NULL;
    }
    str_copy(m->id, sizeof(m->id), m->link.id);
    return m;
}

int gw_master_open_all(void)
{
    uint32_t i;
    int rc = GW_OK;

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);

        if (m == NULL) {
            continue;
        }
        if (gw_link_open(&m->link) != GW_OK) {
            rc = GW_ERR_BUS;
            continue;
        }
        (void)modbus_master_init(&m->mb,
                                 (m->link.kind == GW_LINK_RTU) ? MODBUS_RTU
                                                               : MODBUS_TCP,
                                 1U, master_transport, &m->link,
                                 m->link.timeout_ms);
    }
    return rc;
}

void gw_master_close_all(void)
{
    uint32_t i;

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);

        if (m != NULL) {
            gw_link_close(&m->link);
        }
    }
}

void gw_master_reset(void)
{
    uint32_t i;

    masters_ensure();
    for (i = 0U; i < vec_size(&s_masters); i++) {
        gw_master_t *m = gw_master_at(i);

        if (m == NULL) {
            continue;
        }
        gw_link_close(&m->link);
        for (uint32_t k = 0U; k < vec_size(&m->devs); k++) {
            gw_dev_clear((gw_dev_t *)vec_at(&m->devs, k));
        }
        vec_deinit(&m->devs);
        ros_mem_free(m);
    }
    vec_clear(&s_masters);
}

/* ============================== 读写 ============================== */

int gw_master_read(gw_master_t *m, uint8_t addr, uint8_t reg, uint16_t start,
                   uint16_t count, uint16_t *regs, uint8_t *bits)
{
    if (m == NULL) {
        return GW_ERR_PARAM;
    }
    modbus_master_set_address(&m->mb, addr);

    switch (reg) {
    case GW_REG_HOLDING:
        return modbus_master_read_holding(&m->mb, start, count, regs);
    case GW_REG_INPUT:
        return modbus_master_read_input(&m->mb, start, count, regs);
    case GW_REG_COIL:
        return modbus_master_read_coils(&m->mb, start, count, bits);
    case GW_REG_DISCRETE:
        return modbus_master_read_discrete(&m->mb, start, count, bits);
    default:
        return GW_ERR_PARAM;
    }
}

int gw_master_write_reg(gw_master_t *m, uint8_t addr, uint16_t reg_addr,
                        uint16_t value)
{
    if (m == NULL) {
        return GW_ERR_PARAM;
    }
    modbus_master_set_address(&m->mb, addr);
    return modbus_master_write_reg(&m->mb, reg_addr, value);
}
