/*
 * app_config.c - STM32F103CBT6 应用配置持久化
 *
 * 加载流程：
 *   boot_kv_init() -> config_init(注入 fkv 回调) -> 加载 master；
 *   modbus 配置通过 config_load/save 复用同一 fkv 实例。
 *
 * master 与 modbus 配置都通过 config_* 按键读写，互不影响。
 */

#include "app_config.h"

#include "boot_kv.h"
#include "config.h"
#include "fkv.h"
#include "log.h"
#include "modbus_server_config.h"
#include "ros_mem.h"

#include <string.h>

/* ============================== fkv 后端适配 ============================== */

/* 配置项寄存器地址（统一在此分配） */
#define APP_CFG_REG_MASTER  0x0100U
#define APP_CFG_REG_MODBUS  0x0000U

/* 类型化写入：flatten 成连续字节后存 fkv */
static int kv_set(const config_item_t *item, const void *data)
{
    uint8_t buf[BOOT_KV_MAX_VALUE];
    int n;
    int rc;

    if (item == NULL || data == NULL || item->flatten == NULL) {
        return CONFIG_ERR_PARAM;
    }
    n = item->flatten(data, buf, (uint32_t)sizeof(buf));
    if (n < 0) {
        return CONFIG_ERR_SIZE;
    }
    rc = fkv_put(boot_kv(), item->id, buf, (uint32_t)n);
    if (rc == FKV_OK) {
        return CONFIG_OK;
    }
    return (rc == FKV_ERR_INVAL) ? CONFIG_ERR_SIZE : CONFIG_ERR_IO;
}

/* 类型化读取：fkv 取原始字节后 unflatten，返回 ros_mem 结构体 */
static void *kv_get(const config_item_t *item)
{
    uint8_t buf[BOOT_KV_MAX_VALUE];
    uint32_t len = 0U;
    void *out;
    int rc;

    if (item == NULL || item->unflatten == NULL) {
        return NULL;
    }
    rc = fkv_get(boot_kv(), item->id, buf, (uint32_t)sizeof(buf), &len);
    if (rc != FKV_OK) {
        return NULL;
    }
    out = ros_mem_malloc(item->size);
    if (out == NULL) {
        return NULL;
    }
    memset(out, 0, item->size);
    if (item->unflatten(out, buf, len) < 0) {
        ros_mem_free(out);
        return NULL;
    }
    return out;
}

static int kv_exists(const config_item_t *item)
{
    return (item != NULL) ? fkv_exists(boot_kv(), item->id) : 0;
}

static int kv_delete(const config_item_t *item)
{
    int rc;

    if (item == NULL) {
        return CONFIG_ERR_PARAM;
    }
    rc = fkv_del(boot_kv(), item->id);

    return (rc == FKV_OK || rc == FKV_ERR_NOENT) ? CONFIG_OK : CONFIG_ERR_IO;
}

static const config_ops_t s_kv_ops = {
    .set = kv_set,
    .get = kv_get,
    .exists = kv_exists,
    .delete = kv_delete
};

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
    uint8_t need_master = 0U;
    uint8_t need_modbus = 0U;

    if (boot_kv_init() != 0) {
        LOG_E("cfg", "kv init failed");
        return -1;
    }

    /* 注入 fkv 回调：后续 config_* 复用该实例 */
    (void)config_init(&s_kv_ops);

    /* 注册配置类型：寄存器地址在此统一分配 */
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, APP_CFG_REG_MASTER);
    CFG_REGISTER(APP_CFG_KEY_MODBUS, modbus_cfg_t, APP_CFG_REG_MODBUS);
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0020U);

    master_defaults();
    {
        master_cfg_t *loaded = (master_cfg_t *)config_load(MASTER_CFG_KEY);

        if (loaded != NULL) {
            s_master = *loaded;
            ros_mem_free(loaded);
            master_log();
        } else {
            need_master = 1U;
        }
    }

    modbus_defaults();
    {
        modbus_cfg_t *loaded = (modbus_cfg_t *)config_load(APP_CFG_KEY_MODBUS);

        if (loaded != NULL) {
            if (loaded->magic != MODBUS_CFG_MAGIC) {
                LOG_W("cfg", "modbus magic mismatch, use defaults");
                need_modbus = 1U;
            } else {
                s_modbus = *loaded;
                modbus_log();
            }
            ros_mem_free(loaded);
        } else {
            need_modbus = 1U;
        }
    }

    s_ready = 1U;
    if (need_master != 0U) {
        (void)app_config_save_master();
    }
    if (need_modbus != 0U) {
        (void)app_config_save_modbus();
    }

    return 0;
}

int app_config_reload(void)
{
    master_cfg_t *master;
    modbus_cfg_t *modbus;

    if (s_ready == 0U) {
        return -1;
    }

    master_defaults();
    master = (master_cfg_t *)config_load(MASTER_CFG_KEY);
    if (master != NULL) {
        s_master = *master;
        ros_mem_free(master);
    }

    modbus_defaults();
    modbus = (modbus_cfg_t *)config_load(APP_CFG_KEY_MODBUS);
    if (modbus != NULL) {
        if (modbus->magic == MODBUS_CFG_MAGIC) {
            s_modbus = *modbus;
        }
        ros_mem_free(modbus);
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
    if (config_save(MASTER_CFG_KEY, &s_master,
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
