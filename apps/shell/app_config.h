#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/*
 * app_config.h - PC Shell 的配置（存到 VFS 文件）
 *
 * 只保留 Modbus 从站参数；平台接入参数（master_cfg_t）由
 * src/master/master_config.h 定义并注册。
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

/* 配置键（对应 /cfg/<key>.json） */
#define APP_CFG_KEY_MODBUS      "modbus"
#define APP_CFG_VERSION         1U

/* Modbus 保持寄存器映射起始地址（config_item_t.register_address） */
#define APP_CFG_REG_MODBUS      0x0000U

/* Modbus 参数：TCP 版本使用 address 作为单元标识（unit id） */
#define MODBUS_CFG_FIELDS(X) \
    X(uint8,  address,  1) \
    X(uint32, baudrate, 9600) \
    X(uint8,  parity,   0) \
    X(uint8,  stop_bits, 0)

STRUCT_DEFINE(modbus_cfg_t, MODBUS_CFG_FIELDS)

/* 初始化：注入 VFS 后端并注册 modbus 配置类型 */
int app_config_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CONFIG_H */
