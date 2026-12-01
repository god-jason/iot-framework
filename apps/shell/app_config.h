#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/*
 * app_config.h - PC Shell 的配置（RAM 模拟 KV）
 *
 * 结构与 apps/f103cb 保持一致，便于两端共用 Modbus 寄存器映射：
 *   master_cfg_t : 接入 IoT-DMP 平台的连接参数
 *   modbus_cfg_t : Modbus 从站参数（TCP 版本仅保留地址字段）
 *
 * PC 上没有 Flash，app_config.c 用一段 RAM 模拟 fkv 双区，
 * 进程退出后配置丢失；接口与 STM32 版本一致，后续可换文件/Flash 后端。
 */

#include <stdint.h>

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* KV 键 */
#define APP_CFG_KEY_MASTER      0x43464732U     /* 'CFG2' */
#define APP_CFG_KEY_MODBUS      0x43464733U     /* 'CFG3' */
#define APP_CFG_VERSION         1U

#define MASTER_CFG_MAGIC        0x4D415331U     /* 'MAS1' */
#define MODBUS_CFG_MAGIC        0x4D4F4431U     /* 'MOD1' */

/* Modbus 保持寄存器映射起始地址（config_item_t.register_address） */
#define APP_CFG_REG_MODBUS      0x0000U
#define APP_CFG_REG_MASTER      0x0100U

/* 平台连接参数 */
#define MASTER_CFG_FIELDS(X) \
    X(uint32, magic,          MASTER_CFG_MAGIC) \
    X(string, host,           "47.114.32.128", 32) \
    X(uint16, port,           1883) \
    X(string, device_id,      "abe3b1849d344789924e75adb249", 40) \
    X(string, model_id,       "36e65ed9b72b4610acaa45b2561a", 40) \
    X(string, model_secret,   "123456", 32) \
    X(uint16, keepalive_s,    60) \
    X(bool,   clean_session,  true)

STRUCT_DEFINE(master_cfg_t, MASTER_CFG_FIELDS)

/* Modbus 参数：TCP 版本使用 address 作为单元标识（unit id） */
#define MODBUS_CFG_FIELDS(X) \
    X(uint32, magic,    MODBUS_CFG_MAGIC) \
    X(uint8,  address,  1) \
    X(uint32, baudrate, 9600) \
    X(uint8,  parity,   0) \
    X(uint8,  stop_bits, 0)

STRUCT_DEFINE(modbus_cfg_t, MODBUS_CFG_FIELDS)

/* 初始化：绑定 RAM KV 并加载两份配置（无记录/校验失败时使用默认值） */
int app_config_init(void);

/* 只读访问（app_config_init 之后有效） */
const master_cfg_t *app_config_master(void);
const modbus_cfg_t *app_config_modbus(void);

/* 从 KV 重新加载两份配置并刷新内存副本 */
int app_config_reload(void);

/* 可写访问：修改字段后调用对应的 save */
master_cfg_t *app_config_master_mut(void);
modbus_cfg_t *app_config_modbus_mut(void);

/* 保存到 KV；返回 0 成功 */
int app_config_save_master(void);
int app_config_save_modbus(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CONFIG_H */
