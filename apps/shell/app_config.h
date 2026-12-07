#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/*
 * app_config.h - PC Shell 的配置（存到 VFS 文件）
 *
 * 配置类型由组件定义：
 *   master_cfg_t         -> src/master/master_config.h（master_init 注册）
 *   modbus_server_cfg_t  -> src/modbus_server/modbus_server_config.h
 *
 * PC 上没有内部 Flash，app_config.c 把配置项存成文件 "/cfg/<key>.json"，
 * 通过 VFS 落到 PC 测试文件系统 files/（app_fs_init 挂载的根），
 * 即磁盘上的 files/cfg/<key>.json；进程重启后可重新加载。
 */

#include <stdint.h>

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化：注入 VFS 后端并注册 modbus 配置类型 */
int app_config_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CONFIG_H */
