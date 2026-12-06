/*
 * app_master.c - STM32F103CBT6 平台接入参数初始化（精简版）
 *
 * 与 f407ve 的 app_master 共用同一份平台参数（host/port/device_id/
 * model_id/model_secret/keepalive），但本固件未编译 roshell、net、mqtt
 * 与 ML307 驱动，因此暂不建立 4G/MQTT 连接，只做参数校验与打印。
 *
 * 后续接入 4G 时，在这里复用 f407ve 的连接流程：
 *   app_ml307_ensure() -> master_init() -> master_start() -> master_tick()。
 */

#include "app_master.h"

#include "log.h"

#include <stddef.h>

static const master_cfg_t *s_master;

int app_master_init(void)
{
    const master_cfg_t *cfg = app_config_master();

    if (cfg == NULL) {
        LOG_E("master", "config not ready");
        return -1;
    }
    s_master = cfg;

    if (cfg->host[0] == '\0' || cfg->device_id[0] == '\0') {
        LOG_W("master", "host/device_id empty, platform disabled");
        return -1;
    }

    LOG_I("master", "platform %s:%u id=%s model=%s keepalive=%u",
          cfg->host, (unsigned)cfg->port, cfg->device_id, cfg->model_id,
          (unsigned)cfg->keepalive_s);
    LOG_I("master", "4G/MQTT link not built in this firmware (reserved)");
    return 0;
}

const master_cfg_t *app_master_config(void)
{
    return s_master;
}
