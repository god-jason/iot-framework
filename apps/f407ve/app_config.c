/*
 * app_config.c - STM32F407VET6 应用配置持久化（KV 区）
 *
 * 职责：
 *   - 定义配置结构体与默认值；
 *   - 启动时从 KV 区加载（无记录/校验失败/长度不符则用默认值）；
 *   - boot_count +1 并保存，复位后可见计数增长（验证掉电保持）。
 *
 * 存储：src/config 不绑定介质，本文件注入 fkv 回调（src/fkv 双区滚动 +
 * Commit），键为 BOOT_KV_KEY_CONFIG；config 为单例，初始化一次后直接读写。
 */

#include "app_config.h"

#include "boot_kv.h"
#include "config.h"
#include "fkv.h"
#include "log.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "ros_mem.h"
#include "strings.h"

#include <string.h>

/* 配置项寄存器地址（统一在此分配） */
#define APP_CFG_REG_MASTER  0x0100U

/* ============================== fkv 后端适配 ============================== */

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

static app_config_t s_cfg;
static uint8_t s_ready;

/* 先清零（含对齐填充），再按字段表填默认值 */
static void app_cfg_defaults(void *data)
{
    app_config_t *cfg = (app_config_t *)data;

    memset(cfg, 0, sizeof(*cfg));
    app_config_t_defaults(cfg);
}

/* 打印当前配置（浮点按千分位整数输出，避免依赖 %f） */
static void app_cfg_show(const void *data)
{
    const app_config_t *cfg = (const app_config_t *)data;
    int whole = (int)cfg->threshold;
    int frac = (int)((cfg->threshold - (float)whole) * 1000.0f);

    LOG_I("cfg", "id=%u mode=%u thr=%d.%03d boot=%u",
          (unsigned)cfg->device_id, (unsigned)cfg->mode, whole, frac,
          (unsigned)cfg->boot_count);
    LOG_I("cfg", "mqtt %s:%u id=%s model=%s",
          cfg->mqtt_host, (unsigned)cfg->mqtt_port,
          cfg->mqtt_device_id, cfg->mqtt_model_id);
}

/* 把 app_config_t 的 mqtt 参数同步到 master_cfg_t（键 MASTER_CFG_KEY） */
static int master_cfg_sync(void)
{
    master_cfg_t m;

    memset(&m, 0, sizeof(m));
    STRUCT_DEFAULTS(master_cfg_t, &m);
    (void)str_copy(m.host, sizeof(m.host), s_cfg.mqtt_host);
    m.port = s_cfg.mqtt_port;
    (void)str_copy(m.device_id, sizeof(m.device_id), s_cfg.mqtt_device_id);
    (void)str_copy(m.model_id, sizeof(m.model_id), s_cfg.mqtt_model_id);
    (void)str_copy(m.model_secret, sizeof(m.model_secret),
                   s_cfg.mqtt_model_secret);
    m.keepalive_s = s_cfg.mqtt_keepalive_s;
    m.clean_session = s_cfg.mqtt_clean_session;

    return (config_save(MASTER_CFG_KEY, &m, sizeof(m)) == CONFIG_OK) ? 0 : -1;
}

int app_config_init(void)
{
    app_config_t *loaded;

    if (boot_kv_init() != 0) {
        LOG_E("cfg", "kv init failed");
        return -1;
    }
    (void)config_init(&s_kv_ops);

    /* 先注册类型，config_load/save 才能按 id 找到 flatten/unflatten */
    CFG_REGISTER(BOOT_KV_KEY_CONFIG, app_config_t, 0U);

    app_cfg_defaults(&s_cfg);
    loaded = (app_config_t *)config_load(BOOT_KV_KEY_CONFIG);
    if (loaded != NULL) {
        if (loaded->magic != APP_CONFIG_MAGIC) {
            LOG_W("cfg", "magic mismatch 0x%X, use defaults",
                  (unsigned)loaded->magic);
        } else {
            s_cfg = *loaded;
            LOG_I("cfg", "loaded:");
            app_cfg_show(&s_cfg);
        }
        ros_mem_free(loaded);
    } else {
        LOG_I("cfg", "no config, use defaults");
    }

    s_cfg.boot_count++;
    s_ready = 1U;

    /* master 接入参数同步到 src/master 的配置项（地址在此分配） */
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, APP_CFG_REG_MASTER);
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0020U);
    if (master_cfg_sync() != 0) {
        LOG_W("cfg", "master config sync failed");
    }

    return app_config_save();
}

const app_config_t *app_config_get(void)
{
    return &s_cfg;
}

int app_config_save(void)
{
    if (s_ready == 0U) {
        return -1;
    }
    s_cfg.magic = APP_CONFIG_MAGIC;
    if (config_save(BOOT_KV_KEY_CONFIG, &s_cfg,
                        sizeof(s_cfg)) != CONFIG_OK) {
        LOG_E("cfg", "save failed");
        return -1;
    }
    return 0;
}
