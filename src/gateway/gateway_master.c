/*
 * gateway_master.c - 主站管理（链路 + 设备集合 + Modbus 收发）
 *
 * 全局主站表用 vec_t 动态存放（元素为 gateway_master_t*）；
 * 每条主站一个 modbus_master_t，收发走 gateway_link 提供的字节流。
 */

#include "gateway_master.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "modbus.h"

#include <string.h>

static vec_t s_masters;                   /* gateway_master_t* */
static bool  s_ready;

static void masters_ensure(void)
{
    if (!s_ready) {
        (void)vec_init(&s_masters, sizeof(gateway_master_t *), 2U);
        s_ready = true;
    }
}

/* ============================== 表访问 ============================== */

static uint32_t gateway_master_count_impl(void)
{
    masters_ensure();
    return vec_size(&s_masters);
}

uint32_t gateway_master_count(void)
{
    return gateway_master_count_impl();
}

static gateway_master_t *gateway_master_at_impl(uint32_t index)
{
    gateway_master_t **pp = (gateway_master_t **)vec_at(&s_masters, index);

    return (pp != NULL) ? *pp : NULL;
}

gateway_master_t * gateway_master_at(uint32_t index)
{
    return gateway_master_at_impl(index);
}

static gateway_master_t *gateway_master_find_impl(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m != NULL && strcmp(m->id, id) == 0) {
            return m;
        }
    }
    return NULL;
}

gateway_master_t * gateway_master_find(const char *id)
{
    return gateway_master_find_impl(id);
}

/* ============================== 增删 ============================== */

static gateway_master_t *gateway_master_add_impl(const var_t *obj)
{
    gateway_master_t *m;
    int rc;

    masters_ensure();
    if (obj == NULL) {
        return NULL;
    }
    if (vec_size(&s_masters) >= GATEWAY_MAX_LINKS) {
        return NULL;
    }
    m = (gateway_master_t *)ros_mem_calloc(1U, sizeof(gateway_master_t));
    if (m == NULL) {
        return NULL;
    }
    rc = gateway_link_parse(&m->link, obj);
    if (rc != GATEWAY_OK) {
        ros_mem_free(m);
        return NULL;
    }
    m->link.index = (uint8_t)vec_size(&s_masters);
    if (vec_init(&m->devs, sizeof(gateway_dev_t), 4U) != 0) {
        ros_mem_free(m);
        return NULL;
    }
    (void)modbus_master_init(&m->mb,
                             (m->link.kind == GATEWAY_LINK_RTU) ? MODBUS_RTU
                                                           : MODBUS_TCP,
                             1U, NULL, m->link.timeout_ms);
    if (vec_push(&s_masters, &m) != 0) {
        vec_deinit(&m->devs);
        ros_mem_free(m);
        return NULL;
    }
    str_copy(m->id, sizeof(m->id), m->link.id);
    return m;
}

gateway_master_t * gateway_master_add(const var_t *obj)
{
    return gateway_master_add_impl(obj);
}

static int gateway_master_open_all_impl(void)
{
    uint32_t i;
    uint32_t opened = 0U;
    uint32_t failed = 0U;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m == NULL) {
            continue;
        }
        if (gateway_link_open(&m->link) != GATEWAY_OK) {
            failed++;
            continue;                       /* 该链路保持关闭，不影响其它链路 */
        }
        opened++;
        /* 链路已就绪：把字节流交给 modbus 主站 */
        (void)modbus_master_init(&m->mb,
                                 (m->link.kind == GATEWAY_LINK_RTU) ? MODBUS_RTU
                                                               : MODBUS_TCP,
                                 1U, gateway_link_stream(&m->link),
                                 m->link.timeout_ms);
        modbus_master_set_gap(&m->mb, m->link.gap_ms);
    }
    /* 允许部分成功：只有全部链路都失败才算错误 */
    if (failed > 0U && opened == 0U) {
        return GATEWAY_ERR_BUS;
    }
    return GATEWAY_OK;
}

int gateway_master_open_all(void)
{
    return gateway_master_open_all_impl();
}

static void gateway_master_close_all_impl(void)
{
    uint32_t i;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m != NULL) {
            gateway_link_close(&m->link);
        }
    }
}

void gateway_master_close_all(void)
{
    gateway_master_close_all_impl();
}

static void gateway_master_reset_impl(void)
{
    uint32_t i;

    masters_ensure();
    for (i = 0U; i < vec_size(&s_masters); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m == NULL) {
            continue;
        }
        gateway_link_close(&m->link);
        for (uint32_t k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_clear((gateway_dev_t *)vec_at(&m->devs, k));
        }
        vec_deinit(&m->devs);
        ros_mem_free(m);
    }
    vec_clear(&s_masters);
}

void gateway_master_reset(void)
{
    gateway_master_reset_impl();
}

/* ============================== 读写 ============================== */

static int gateway_master_read_impl(gateway_master_t *m, uint8_t addr, uint8_t reg, uint16_t start,
                   uint16_t count, uint16_t *regs, uint8_t *bits)
{
    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    modbus_master_set_address(&m->mb, addr);

    switch (reg) {
    case GATEWAY_REG_HOLDING:
        return modbus_master_read_holding(&m->mb, start, count, regs);
    case GATEWAY_REG_INPUT:
        return modbus_master_read_input(&m->mb, start, count, regs);
    case GATEWAY_REG_COIL:
        return modbus_master_read_coils(&m->mb, start, count, bits);
    case GATEWAY_REG_DISCRETE:
        return modbus_master_read_discrete(&m->mb, start, count, bits);
    default:
        return GATEWAY_ERR_PARAM;
    }
}

int gateway_master_read(gateway_master_t *m, uint8_t addr, uint8_t reg, uint16_t start,
                   uint16_t count, uint16_t *regs, uint8_t *bits)
{
    return gateway_master_read_impl(m, addr, reg, start, count, regs, bits);
}

static int gateway_master_write_reg_impl(gateway_master_t *m, uint8_t addr, uint16_t reg_addr,
                        uint16_t value)
{
    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    modbus_master_set_address(&m->mb, addr);
    return modbus_master_write_reg(&m->mb, reg_addr, value);
}

int gateway_master_write_reg(gateway_master_t *m, uint8_t addr, uint16_t reg_addr,
                        uint16_t value)
{
    return gateway_master_write_reg_impl(m, addr, reg_addr, value);
}


