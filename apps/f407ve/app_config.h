#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/*
 * app_config.h - STM32F407VET6 的配置（存到内部 Flash KV）
 *
 * 配置类型由组件定义：
 *   master_cfg_t         -> src/master/master_config.h
 *   modbus_server_cfg_t  -> src/modbus_server/modbus_server_config.h
 *
 * 与 apps/shell 的 app_config 结构一致，仅存储后端不同：
 * 这里用 src/fkv 的 boot_kv 双区滚动日志保存配置。
 */

#include <stdint.h>

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化：注入 fkv 后端并注册 modbus/master 配置类型 */
int app_config_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CONFIG_H */
