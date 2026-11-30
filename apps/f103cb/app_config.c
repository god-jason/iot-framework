/*
 * app_config.c - STM32F103CBT6 应用配置持久化
 *
 * 加载流程：
 *   boot_kv_init() -> config_init(绑定 fkv) -> 加载 master；
 *   modbus 配置通过 config_load/save 复用同一 fkv 实例。
 *
 * master 与 modbus 配置都通过 config_* 按键读写，互不影响。
 */

#include "app_config.h"

#include "boot_kv.h"
#include "config.h"
#include "log.h"

#include <string.h>

static master_cfg_t s_master;
static modbus_cfg_t s_modbus;
static uint8_t s_ready;

/* 先清零（含对齐填充），再按字段表填默认值 */
static void master_defaults(void)
{
    memset(&s_master, 0, sizeof(s_master));
    STRUCT_DEFAULTS(master_cfg_t, &s_master);
}

static void modbus_defaults(void)
{
    memset(&s_modbus, 0, sizeof(s_modbus));
    STRUCT_DEFAULTS(modbus_cfg_t, &s_modbus);
}

static void master_log(void)
{
    LOG_I("cfg", "master %s:%u id=%s model=%s keepalive=%u",
          s_master.host, (unsigned)s_master.port, s_master.device_id,
          s_master.model_id, (unsigned)s_master.keepalive_s);
}

static void modbus_log(void)
{
    LOG_I("cfg", "modbus addr=%u baud=%lu parity=%u stop=%u",
          (unsigned)s_modbus.address, (unsigned long)s_modbus.baudrate,
          (unsigned)s_modbus.parity, (unsigned)s_modbus.stop_bits);
}

int app_config_init(void)
{
    int rc;
    uint8_t need_master = 0U;
    uint8_t need_modbus = 0U;

    if (boot_kv_init() != 0) {
        LOG_E("cfg", "kv init failed");
        return -1;
    }

    /* 绑定 fkv 实例：后续 config_* 复用该实例 */
    (void)config_init(boot_kv(), APP_CFG_VERSION,
                      (uint32_t)sizeof(s_master));

    master_defaults();
    rc = config_load(APP_CFG_KEY_MASTER, &s_master, sizeof(s_master));
    if (rc == CONFIG_OK) {
        if (s_master.magic != MASTER_CFG_MAGIC) {
            LOG_W("cfg", "master magic 0x%lX mismatch, use defaults",
                  (unsigned long)s_master.magic);
            master_defaults();
            need_master = 1U;
        } else {
            master_log();
        }
    } else if (rc == CONFIG_NONE) {
        need_master = 1U;
    } else {
        LOG_W("cfg", "master load failed (%d), use defaults", rc);
        master_defaults();
        need_master = 1U;
    }

    modbus_defaults();
    rc = config_load(APP_CFG_KEY_MODBUS, &s_modbus, sizeof(s_modbus));
    if (rc == CONFIG_OK) {
        if (s_modbus.magic != MODBUS_CFG_MAGIC) {
            LOG_W("cfg", "modbus magic mismatch, use defaults");
            modbus_defaults();
            need_modbus = 1U;
        } else {
            modbus_log();
        }
    } else if (rc == CONFIG_NONE) {
        need_modbus = 1U;
    } else {
        LOG_W("cfg", "modbus load failed (%d), use defaults", rc);
        modbus_defaults();
        need_modbus = 1U;
    }

    s_ready = 1U;
    if (need_master != 0U) {
        (void)app_config_save_master();
    }
    if (need_modbus != 0U) {
        (void)app_config_save_modbus();
    }

    /* 注册为配置项：Modbus FC03/06/10 按 register_address + size 命中 */
    CFG_REGISTER(APP_CFG_KEY_MASTER, master_cfg_t, APP_CFG_REG_MASTER);
    CFG_REGISTER(APP_CFG_KEY_MODBUS, modbus_cfg_t, APP_CFG_REG_MODBUS);
    return 0;
}

int app_config_reload(void)
{
    int rc;

    if (s_ready == 0U) {
        return -1;
    }

    master_defaults();
    rc = config_load(APP_CFG_KEY_MASTER, &s_master, sizeof(s_master));
    if (rc != CONFIG_OK || s_master.magic != MASTER_CFG_MAGIC) {
        master_defaults();
    }

    modbus_defaults();
    rc = config_load(APP_CFG_KEY_MODBUS, &s_modbus, sizeof(s_modbus));
    if (rc != CONFIG_OK || s_modbus.magic != MODBUS_CFG_MAGIC) {
        modbus_defaults();
    }
    return 0;
}

const master_cfg_t *app_config_master(void)
{
    return &s_master;
}

const modbus_cfg_t *app_config_modbus(void)
{
    return &s_modbus;
}

master_cfg_t *app_config_master_mut(void)
{
    return &s_master;
}

modbus_cfg_t *app_config_modbus_mut(void)
{
    return &s_modbus;
}

int app_config_save_master(void)
{
    if (s_ready == 0U) {
        return -1;
    }
    s_master.magic = MASTER_CFG_MAGIC;
    if (config_save(APP_CFG_KEY_MASTER, &s_master,
                        sizeof(s_master)) != CONFIG_OK) {
        LOG_E("cfg", "master save failed");
        return -1;
    }
    return 0;
}

int app_config_save_modbus(void)
{
    if (s_ready == 0U) {
        return -1;
    }
    s_modbus.magic = MODBUS_CFG_MAGIC;
    if (config_save(APP_CFG_KEY_MODBUS, &s_modbus,
                        sizeof(s_modbus)) != CONFIG_OK) {
        LOG_E("cfg", "modbus save failed");
        return -1;
    }
    return 0;
}
