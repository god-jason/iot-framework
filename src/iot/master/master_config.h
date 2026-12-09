#ifndef MASTER_CONFIG_H
#define MASTER_CONFIG_H

/*
 * master_config.h - 平台接入配置结构（由 master 组件持有）
 *
 * 配置项以 MASTER_CFG_KEY 注册到 src/storage/config；寄存器地址由应用在
 * app_main.c 的 app_config_init() 中用 CFG_REGISTER 统一分配。master_start() 启动时读取。
 */

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 配置键（寄存器地址由应用分配） */
#define MASTER_CFG_KEY          "master"

/* 平台连接参数 */
#define MASTER_CFG_FIELDS(X) \
    X(string, host,           "47.114.32.128", 32) \
    X(uint16, port,           1883) \
    X(string, device_id,      "abe3b1849d344789924e75adb249", 40) \
    X(string, model_id,       "36e65ed9b72b4610acaa45b2561a", 40) \
    X(string, model_secret,   "123456", 32) \
    X(uint16, keepalive_s,    60) \
    X(bool,   clean_session,  true)

STRUCT_DEFINE(master_cfg_t, MASTER_CFG_FIELDS)

#ifdef __cplusplus
}
#endif

#endif /* MASTER_CONFIG_H */
