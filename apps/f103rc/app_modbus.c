/*
 * app_modbus.c - PC Shell 的 Modbus RTU 从站（走 hal_uart）
 *
 * 传输层：modbus_server_default（按配置 /cfg/modbus.json 的 uart 打开串口，
 *         PC 上即 pc_uart 模拟的 TCP 端口），RTU 定帧与应答由
 *         modbus_server_tick() 完成；
 * 寄存器映射：整段保持寄存器挂读/写回调，回调按 src/config 的注册项
 *         （register_address + size）命中配置结构体；写命中立即 config_save()，
 *         配置以 JSON 落到 /cfg/<key>.json。
 */

#include "app_modbus.h"

#include "config.h"
#include "log.h"
#include "master_config.h"
#include "modbus_server.h"
#include "modbus_server_config.h"
#include "modbus_server_default.h"
#include "ros_mem.h"
#include "string_stream.h"

#include <string.h>

/* 单个配置项的缓冲上限（取当前配置中较大者） */
#define MB_CFG_BUF_SIZE \
    ((sizeof(master_cfg_t) > sizeof(modbus_server_cfg_t)) ? \
     (uint16_t)sizeof(master_cfg_t) : (uint16_t)sizeof(modbus_server_cfg_t))

/* 当前命中的配置项缓存（单从站实例） */
static struct {
    uint8_t cfg_buf[MB_CFG_BUF_SIZE];
    const config_item_t *cfg_item;
} s_cfg;

/* ============================== 配置项命中 ============================== */

static uint16_t mb_item_regs(const config_item_t *item)
{
    return (uint16_t)((item->size + 1U) / 2U);
}

static const config_item_t *mb_item_find(uint16_t reg, uint16_t *offset)
{
    uint32_t i;
    uint32_t n = config_item_count();

    for (i = 0U; i < n; i++) {
        const config_item_t *item = config_item_at(i);
        uint16_t off;

        if (item == NULL || item->size > MB_CFG_BUF_SIZE ||
            reg < item->register_address) {
            continue;
        }
        off = (uint16_t)(reg - item->register_address);
        if (off < mb_item_regs(item)) {
            *offset = off;
            return item;
        }
    }
    return NULL;
}

/* 无记录时用字段表默认值填充（from_json 见缺失字段会填默认） */
static bool mb_item_defaults(const config_item_t *item)
{
    string_stream_t ss;
    bool ok;

    if (item->from_json_stream == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, "{}", 2U) != 0) {
        return false;
    }
    memset(s_cfg.cfg_buf, 0, item->size);
    ok = item->from_json_stream(s_cfg.cfg_buf, (stream_t *)&ss);
    string_stream_close(&ss);
    return ok;
}

/* 取配置项内容：命中项变化时重新加载；无记录时用默认值 */
static uint8_t *mb_item_data(const config_item_t *item)
{
    void *loaded;

    if (item == NULL) {
        return NULL;
    }
    if (s_cfg.cfg_item != item) {
        loaded = config_load(item->id);
        if (loaded != NULL) {
            memcpy(s_cfg.cfg_buf, loaded, item->size);
            ros_mem_free(loaded);
        } else if (!mb_item_defaults(item)) {
            s_cfg.cfg_item = NULL;
            return NULL;
        }
        s_cfg.cfg_item = item;
    }
    return s_cfg.cfg_buf;
}

/* ============================== 寄存器读写 ============================== */

/* FC03：读保持寄存器；未命中配置项的地址返回 0 */
static int mb_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    uint16_t i;

    (void)user;
    if (values == NULL || (uint32_t)addr + qty > 0x10000U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        const config_item_t *item;
        const uint8_t *data;
        uint16_t off;
        uint16_t pos;

        item = mb_item_find((uint16_t)(addr + i), &off);
        data = mb_item_data(item);
        if (data == NULL) {
            values[i] = 0U;
            continue;
        }
        /* 寄存器值 = 结构体对应的 16 位单元（小端，低字节在前） */
        pos = (uint16_t)(off * 2U);
        values[i] = (uint16_t)data[pos];
        if ((uint16_t)(pos + 1U) < item->size) {
            values[i] = (uint16_t)(values[i] | ((uint16_t)data[pos + 1U] << 8));
        }
    }
    return 0;
}

/* FC06 / FC10：写寄存器；命中项后整体写回配置后端（JSON 文件） */
static int mb_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty,
                         void *user)
{
    const config_item_t *item;
    uint16_t off;
    uint8_t *data;
    uint16_t i;

    (void)user;
    if (values == NULL || (uint32_t)addr + qty > 0x10000U) {
        return -1;
    }

    item = mb_item_find(addr, &off);
    if (item == NULL || (uint32_t)off + qty > mb_item_regs(item)) {
        return -1;                          /* 未命中或跨越配置项 */
    }
    data = mb_item_data(item);
    if (data == NULL) {
        return -1;
    }

    for (i = 0U; i < qty; i++) {
        uint16_t pos = (uint16_t)((off + i) * 2U);

        data[pos] = (uint8_t)(values[i] & 0xFFU);
        if ((uint16_t)(pos + 1U) < item->size) {
            data[pos + 1U] = (uint8_t)(values[i] >> 8);
        }
    }
    /* 写回配置后端：/cfg/<key>.json 立即更新 */
    return (config_save(item->id, data, item->size) == CONFIG_OK) ? 0 : -1;
}

/* ============================== 对外接口 ============================== */

void app_modbus_init(void)
{
    modbus_server_t *srv;
    modbus_reg_range_t range;

    if (modbus_server_default_init() != 0) {
        LOG_E("modbus", "rtu server init failed (check /cfg/modbus.json)");
        return;
    }
    srv = modbus_server_default_instance();
    if (srv == NULL) {
        return;
    }

    /* 整段保持寄存器（0..65534）交给配置映射回调 */
    memset(&range, 0, sizeof(range));
    range.type = MODBUS_REG_HOLDING;
    range.addr = 0U;
    range.qty = 0xFFFFU;
    range.read_cb = mb_read_regs;
    range.write_cb = mb_write_regs;
    if (modbus_server_register_range(srv, &range) != 0) {
        LOG_E("modbus", "register cfg range failed");
        return;
    }

    if (modbus_server_default_start() != 0) {
        LOG_E("modbus", "rtu server start failed");
        return;
    }
    LOG_I("modbus", "rtu slave running (uart%u addr=%u)",
          (unsigned)modbus_server_default_config()->uart,
          (unsigned)modbus_server_address(srv));
}

bool app_modbus_running(void)
{
    return modbus_server_default_running();
}
