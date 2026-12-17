/*
 * app_cfg.c - 温控器配置/状态/手动控制的存取与 Modbus 映射
 *
 * 配置读写作用于内存中的 s_cfg（业务逻辑直接使用），写寄存器后立即落 KV；
 * 状态 s_state 由业务任务实时更新，只读暴露；
 * 手动控制寄存器（0x0100）把风扇强制/远程跳闸/消音三位映射到 Modbus。
 */

#include "app_cfg.h"

#include "boot_kv.h"
#include "common.h"
#include "config.h"
#include "config_fkv.h"
#include "libc/mem.h"
#include "log.h"

#include <string.h>

static app_cfg_t   s_cfg;
static app_state_t s_state;
static bool        s_ready;
static uint16_t    s_ctrl;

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
    s_ctrl = 0U;

    if (boot_kv_init() != 0) {
        LOG_WARN("cfg", "kv init failed, use defaults");
    } else {
        (void)config_fkv_init(boot_kv());
    }

    /* 注册配置项：地址 0x0000 起，供 cfg 命令按 JSON 读写 */
    CFG_REGISTER(APP_CFG_KEY, app_cfg_t, APP_CFG_ADDR);

    app_cfg_reload();
    s_ready = true;

    LOG_INFO("cfg", "C1=%d C2=%d C3=%d C4=%d addr=%u bd=%u",
             (int)s_cfg.fan_stop_t, (int)s_cfg.fan_start_t,
             (int)s_cfg.alarm_t, (int)s_cfg.trip_t,
             (unsigned)s_cfg.slave_addr, (unsigned)s_cfg.baud_idx);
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

int app_cfg_check_field(uint32_t index)
{
    const uint16_t *w = (const uint16_t *)&s_cfg;
    int32_t v = (int32_t)w[index];
    int32_t lo;
    int32_t hi;

    switch (index) {
    case 0U:    /* fan_start_t */
    case 1U:    /* fan_stop_t */
    case 2U:    /* alarm_t */
    case 3U:    /* trip_t */
    case 14U:   /* mem_a */
    case 15U:   /* mem_b */
    case 16U:   /* mem_c */
    case 17U:   /* mem_h */
    case 18U:   /* max_temp */
        lo = -400;
        hi = 2000;
        break;
    case 4U:    /* cal_a */
    case 5U:    /* cal_b */
    case 6U:    /* cal_c */
    case 7U:    /* cal_h */
        lo = -200;
        hi = 200;
        break;
    case 8U:    /* fan_off_min */
        lo = 0;
        hi = 1440;
        break;
    case 9U:    /* manual_fan */
        lo = 0;
        hi = 2;
        break;
    case 10U:   /* door_enable */
        lo = 0;
        hi = 1;
        break;
    case 11U:   /* slave_addr */
        lo = 1;
        hi = 247;
        break;
    case 12U:   /* parity */
        lo = 0;
        hi = 2;
        break;
    case 13U:   /* baud_idx */
        lo = 0;
        hi = 5;
        break;
    case 19U:   /* sim_temp */
        lo = -400;
        hi = 2400;
        break;
    case 20U:   /* sim_enable */
        lo = 0;
        hi = 1;
        break;
    default:
        return -1;
    }

    /* 有符号字段按 int16 解释 */
    if ((index <= 7U) || ((index >= 14U) && (index <= 19U))) {
        v = (int32_t)(int16_t)w[index];
    }
    return ((v < lo) || (v > hi)) ? (int)index : -1;
}

int app_cfg_check_order(void)
{
    if (s_cfg.fan_stop_t > s_cfg.fan_start_t) {
        return 1;
    }
    if (s_cfg.fan_start_t > s_cfg.alarm_t) {
        return 2;
    }
    if (s_cfg.alarm_t > s_cfg.trip_t) {
        return 3;
    }
    return -1;
}

uint32_t app_cfg_field_count(void)
{
    return (uint32_t)(sizeof(app_cfg_t) / sizeof(uint16_t));
}

/* ============================== Modbus 回调 ============================== */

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

int app_cfg_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user)
{
    uint16_t *words = (uint16_t *)&s_cfg;
    uint32_t n = app_cfg_field_count();
    uint32_t i;
    uint32_t k;
    bool bad = false;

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

    for (k = 0U; k < n; k++) {
        if (app_cfg_check_field(k) >= 0) {
            bad = true;
            break;
        }
    }
    if (!bad && (app_cfg_check_order() >= 0)) {
        bad = true;
    }
    if (bad) {
        LOG_WARN("cfg", "invalid value, reload");
        app_cfg_reload();
        return -1;
    }

    (void)app_cfg_save();
    return 0;
}

int app_state_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    const uint16_t *words = (const uint16_t *)&s_state;
    uint32_t n = app_state_reg_count();
    uint32_t i;

    (void)user;
    if (values == NULL) {
        return -1;
    }
    /* ctrl 字段与手动控制位保持同步 */
    s_state.ctrl = s_ctrl;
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

/* 手动控制：写 1 置位、写 0 清位；bit2（消音）写 1 立即生效 */
int app_ctrl_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user)
{
    uint16_t v;

    (void)user;
    if ((values == NULL) || (addr != 0U) || (qty != 1U)) {
        return -1;
    }
    v = values[0];
    s_ctrl = (uint16_t)(v & (APP_CTRL_MANUAL_FAN_ON | APP_CTRL_REMOTE_TRIP |
                             APP_CTRL_BUZZER_MUTE));
    s_state.ctrl = s_ctrl;
    LOG_INFO("ctrl", "bits=0x%04X", (unsigned)s_ctrl);
    return 0;
}

int app_ctrl_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    (void)user;
    if ((values == NULL) || (addr != 0U) || (qty != 1U)) {
        return -1;
    }
    values[0] = s_ctrl;
    return 0;
}

uint16_t app_ctrl_bits(void)
{
    return s_ctrl;
}

bool app_ctrl_manual_fan_on(void)
{
    return (s_ctrl & APP_CTRL_MANUAL_FAN_ON) != 0U;
}

bool app_ctrl_remote_trip(void)
{
    return (s_ctrl & APP_CTRL_REMOTE_TRIP) != 0U;
}

bool app_ctrl_buzzer_mute(void)
{
    return (s_ctrl & APP_CTRL_BUZZER_MUTE) != 0U;
}

void app_ctrl_clear_mute(void)
{
    s_ctrl &= (uint16_t)~APP_CTRL_BUZZER_MUTE;
}
