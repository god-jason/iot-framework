#ifndef MASTER_CONFIG_H
#define MASTER_CONFIG_H

/*
 * master_config.h - 平台接入配置结构（由 master 组件持有）
 *
 * 配置项以 MASTER_CFG_KEY 注册到 src/config，应用通过 cfg 命令或
 * config_load/config_save 读写；master_start() 启动时自动读取。
 */

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 配置键与保持寄存器映射起始地址 */
#define MASTER_CFG_KEY          "master"
#define MASTER_CFG_REG_ADDR     0x0100U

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

/*
 * 注册 master 配置类型（幂等：内部只有一份 config_item_t）。
 * 返回 CONFIG_OK 或 config_register 的错误码。
 */
int master_cfg_register(void);

#ifdef __cplusplus
}
#endif

#endif /* MASTER_CONFIG_H */
