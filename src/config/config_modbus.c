/*
 * config_modbus.c - 配置项到 Modbus 保持寄存器的映射
 *
 * 整段保持寄存器挂读/写回调，回调按 src/config 的注册项
 * （register_address + size）命中配置结构体；写命中立即 config_save()，
 * 由配置后端决定落盘方式（fkv / JSON 文件）。
 */

#include "config_modbus.h"
#include "common.h"
#include "config.h"

#include "libc/mem.h"
#include "string_stream.h"

#include <string.h>

/* 单个配置项的映射缓冲上限（超出该值的配置项不参与映射） */
#ifndef CONFIG_MODBUS_BUF_MAX
#define CONFIG_MODBUS_BUF_MAX 256U
#endif

/* ============================== 配置项命中 ============================== */

static uint16_t config_modbus_item_regs(const config_item_t *item)
{
    return (uint16_t)((item->size + 1U) / 2U);
}

static const config_item_t *config_modbus_item_find(uint16_t reg,
                                                    uint16_t *offset)
{
    uint32_t i;
    uint32_t n = config_item_count();

    for (i = 0U; i < n; i++) {
        const config_item_t *item = config_item_at(i);
        uint16_t off;

        if (item == NULL || item->size > CONFIG_MODBUS_BUF_MAX ||
            reg < item->register_address) {
            continue;
        }
        off = (uint16_t)(reg - item->register_address);
        if (off < config_modbus_item_regs(item)) {
            *offset = off;
            return item;
        }
    }
    return NULL;
}

/* 无记录时用字段表默认值填充（from_json 见缺失字段会填默认） */
static bool config_modbus_item_defaults(const config_item_t *item, uint8_t *buf)
{
    string_stream_t ss;
    bool ok;

    if (item->from_json_stream == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, "{}", 2U) != 0) {
        return false;
    }
    memset(buf, 0, item->size);
    ok = item->from_json_stream(buf, (stream_t *)&ss);
    string_stream_close(&ss);
    return ok;
}

/* 把配置项内容加载到调用方缓冲：有记录用记录值，否则用默认值 */
static bool config_modbus_item_load(const config_item_t *item, uint8_t *buf)
{
    void *loaded = config_load(item->id);

    if (loaded != NULL) {
        memcpy(buf, loaded, item->size);
        free(loaded);
        return true;
    }
    return config_modbus_item_defaults(item, buf);
}

/* ============================== 寄存器读写 ============================== */

int config_modbus_read_regs(uint16_t addr, uint16_t *values, uint16_t qty,
                            void *user)
{
    uint8_t buf[CONFIG_MODBUS_BUF_MAX];
    const config_item_t *cur = NULL;
    bool have = false;
    uint16_t i;

    (void)user;
    if (values == NULL || (uint32_t)addr + qty > 0x10000U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        const config_item_t *item;
        uint16_t off = 0U;
        uint16_t pos;

        item = config_modbus_item_find((uint16_t)(addr + i), &off);
        if (item != cur) {
            cur = item;
            have = (item != NULL) && config_modbus_item_load(item, buf);
        }
        if (!have) {
            values[i] = 0U;
            continue;
        }
        /* 寄存器值 = 结构体对应的 16 位单元（小端，低字节在前） */
        pos = (uint16_t)(off * 2U);
        values[i] = (uint16_t)buf[pos];
        if ((uint16_t)(pos + 1U) < item->size) {
            values[i] = (uint16_t)(values[i] | ((uint16_t)buf[pos + 1U] << 8));
        }
    }
    return 0;
}

int config_modbus_write_regs(uint16_t addr, const uint16_t *values,
                             uint16_t qty, void *user)
{
    uint8_t buf[CONFIG_MODBUS_BUF_MAX];
    const config_item_t *item;
    uint16_t off;
    uint16_t i;

    (void)user;
    if (values == NULL || (uint32_t)addr + qty > 0x10000U) {
        return -1;
    }

    item = config_modbus_item_find(addr, &off);
    if (item == NULL ||
        (uint32_t)off + qty > config_modbus_item_regs(item)) {
        return -1;                          /* 未命中或跨越配置项 */
    }
    if (!config_modbus_item_load(item, buf)) {
        return -1;
    }

    for (i = 0U; i < qty; i++) {
        uint16_t pos = (uint16_t)((off + i) * 2U);

        buf[pos] = (uint8_t)(values[i] & 0xFFU);
        if ((uint16_t)(pos + 1U) < item->size) {
            buf[pos + 1U] = (uint8_t)(values[i] >> 8);
        }
    }
    /* 写回配置后端（fkv / JSON 文件） */
    return (config_save(item->id, buf, item->size) == CONFIG_OK) ? 0 : -1;
}
