/*
 * app_cfg.c - 温控器配置/状态的存取与 Modbus 映射
 *
 * 配置读写都作用于内存中的 s_cfg（业务逻辑直接用它），写寄存器后立即
 * 通过 config_save() 落到 KV；状态 s_state 由业务任务实时更新，只读暴露。
 */

#include "app_cfg.h"

#include "boot_kv.h"
#include "common.h"
#include "config.h"
#include "config_fkv.h"
#include "libc/mem.h"
#include "log.h"

#include <string.h>

/* 配置持久化：KV 键 -> 结构体 */
static app_cfg_t   s_cfg;
static app_state_t s_state;
static bool        s_ready;

/* ============================== 保存 / 载入 ============================== */

int app_cfg_save(void)
{
    if (!s_ready) {
        return -1;
    }
    if (config_save(APP_CFG_KEY, &s_cfg, (uint32_t)sizeof(s_cfg)) != CONFIG_OK) {
        LOG_WARN("cfg", "save failed");
        return -1;
    }
    return 0;
}

void app_cfg_reload(void)
{
    void *p = config_load(APP_CFG_KEY);

    if (p != NULL) {
        memcpy(&s_cfg, p, sizeof(s_cfg));
        free(p);
    } else {
        STRUCT_DEFAULTS(app_cfg_t, &s_cfg);
    }
}

int app_cfg_init(void)
{
    STRUCT_DEFAULTS(app_cfg_t, &s_cfg);
    STRUCT_DEFAULTS(app_state_t, &s_state);
    s_ready = false;

    if (boot_kv_init() != 0) {
        LOG_WARN("cfg", "kv init failed, use defaults");
    } else {
        (void)config_fkv_init(boot_kv());
    }

    /* 注册配置项：地址 0x0000 起，供 cfg 命令按 JSON 读写 */
    CFG_REGISTER(APP_CFG_KEY, app_cfg_t, APP_CFG_ADDR);

    app_cfg_reload();
    s_ready = true;

    LOG_INFO("cfg", "fan %d/%d alarm %d trip %d addr=%u",
             (int)s_cfg.fan_start_t, (int)s_cfg.fan_stop_t,
             (int)s_cfg.alarm_t, (int)s_cfg.trip_t,
             (unsigned)s_cfg.slave_addr);
    return 0;
}

app_cfg_t *app_cfg(void)
{
    return &s_cfg;
}

app_state_t *app_state(void)
{
    return &s_state;
}

/* ============================== 字段校验 ============================== */

/* 字段顺序必须与 APP_CFG_FIELDS 一致 */
int app_cfg_check_field(uint32_t index)
{
    switch (index) {
    case 0U:    /* fan_start_t：-40.0 ~ 150.0℃ */
    case 1U:    /* fan_stop_t */
    case 2U:    /* alarm_t */
    case 3U:    /* trip_t */
        return -1;
    case 4U:    /* cal_a */
    case 5U:    /* cal_b */
    case 6U:    /* cal_c */
    case 7U:    /* cal_h */
        return -1;
    case 8U:    /* fan_cycle_min：0 ~ 1440 分钟 */
        return (s_cfg.fan_cycle_min <= 1440U) ? -1 : (int)index;
    case 9U:    /* manual_fan：0/1/2 */
        return (s_cfg.manual_fan <= 2U) ? -1 : (int)index;
    case 10U:   /* door_enable：0/1 */
        return (s_cfg.door_enable <= 1U) ? -1 : (int)index;
    case 11U:   /* slave_addr：1 ~ 247 */
        return ((s_cfg.slave_addr >= 1U) && (s_cfg.slave_addr <= 247U))
               ? -1 : (int)index;
    default:
        return -1;
    }
}

uint32_t app_cfg_field_count(void)
{
    typedef app_cfg_t self_t;

    return (uint32_t)(sizeof(self_t) / sizeof(uint16_t));
}

/* ============================== Modbus 回调 ============================== */

/* 保持寄存器读：直接取内存中的配置（小端 16 位字） */
int app_cfg_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    const uint16_t *words = (const uint16_t *)&s_cfg;
    uint32_t n = app_cfg_field_count();
    uint32_t i;

    (void)user;
    if (values == NULL) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        uint32_t idx = (uint32_t)addr + i;

        values[i] = (idx < n) ? words[idx] : 0U;
    }
    return 0;
}

/* 保持寄存器写：写入内存后校验并落盘（非法值回退为默认值） */
int app_cfg_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user)
{
    uint16_t *words = (uint16_t *)&s_cfg;
    uint32_t n = app_cfg_field_count();
    uint32_t i;

    (void)user;
    if (values == NULL) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        uint32_t idx = (uint32_t)addr + i;

        if (idx < n) {
            words[idx] = values[i];
        }
    }

    if (app_cfg_check_field(8U) >= 0 || app_cfg_check_field(9U) >= 0 ||
        app_cfg_check_field(10U) >= 0 || app_cfg_check_field(11U) >= 0) {
        LOG_WARN("cfg", "invalid value, reload defaults");
        app_cfg_reload();
        return -1;
    }
    (void)app_cfg_save();
    return 0;
}

/* 输入寄存器读：工作状态（字段全为 16 位，可直接按字拷贝） */
int app_state_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    const uint16_t *words = (const uint16_t *)&s_state;
    uint32_t n = app_state_reg_count();
    uint32_t i;

    (void)user;
    if (values == NULL) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        uint32_t idx = (uint32_t)addr + i;

        values[i] = (idx < n) ? words[idx] : 0U;
    }
    return 0;
}

uint32_t app_state_reg_count(void)
{
    return (uint32_t)(sizeof(app_state_t) / sizeof(uint16_t));
}
