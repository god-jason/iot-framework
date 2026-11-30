#ifndef APP_CONFIG_H
#define APP_CONFIG_H

/*
 * app_config.h - STM32F103CBT6 应用配置（KV 持久化）
 *
 * 两份独立配置，分别以不同 KV 键保存：
 *   master_cfg_t : 接入 IoT-DMP 平台的连接参数
 *   modbus_cfg_t : Modbus RTU 从站参数
 *
 * 字段表用 var_struct.h 的 X 宏描述，缺省值同时写在表里；
 * 修改字段后递增 APP_CFG_VERSION，长度不符时自动回退默认值。
 *
 * 存储：boot_kv（src/fkv）双区滚动，单条记录上限 BOOT_KV_MAX_VALUE（192B），
 *       master_cfg_t 约 156B，modbus_cfg_t 约 16B。
 */

#include <stdint.h>

#include "var_struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* KV 键：避开 Bootloader 的 STATE/CONFIG 键 */
#define APP_CFG_KEY_MASTER      0x43464732U     /* 'CFG2' */
#define APP_CFG_KEY_MODBUS      0x43464733U     /* 'CFG3' */
#define APP_CFG_VERSION         1U

#define MASTER_CFG_MAGIC        0x4D415331U     /* 'MAS1' */
#define MODBUS_CFG_MAGIC        0x4D4F4431U     /* 'MOD1' */

/* Modbus 保持寄存器映射起始地址（config_item_t.register_address） */
#define APP_CFG_REG_MODBUS      0x0000U
#define APP_CFG_REG_MASTER      0x0100U

/* 平台连接参数：与 f407ve 的 app_config 保持一致，便于后续接入 master */
#define MASTER_CFG_FIELDS(X) \
    X(uint32, magic,          MASTER_CFG_MAGIC) \
    X(string, host,           "47.114.32.128", 32) \
    X(uint16, port,           1883) \
    X(string, device_id,      "abe3b1849d344789924e75adb249", 40) \
    X(string, model_id,       "36e65ed9b72b4610acaa45b2561a", 40) \
    X(string, model_secret,   "123456", 32) \
    X(uint16, keepalive_s,    60) \
    X(bool,   clean_session,  true)

STRUCT_DEF(master_cfg_t, MASTER_CFG_FIELDS)

/* Modbus RTU 从站参数：address 1..247；baudrate/parity/stop_bits 重启后生效
 * parity：0=无 1=偶 2=奇；stop_bits：0=1 位 1=2 位（与 HAL 枚举一致） */
#define MODBUS_CFG_FIELDS(X) \
    X(uint32, magic,    MODBUS_CFG_MAGIC) \
    X(uint8,  address,  1) \
    X(uint32, baudrate, 9600) \
    X(uint8,  parity,   0) \
    X(uint8,  stop_bits, 0)

STRUCT_DEF(modbus_cfg_t, MODBUS_CFG_FIELDS)

/* 初始化：挂载 KV 并加载两份配置（无记录/校验失败时使用默认值） */
int app_config_init(void);

/* 只读访问（app_config_init 之后有效） */
const master_cfg_t *app_config_master(void);
const modbus_cfg_t *app_config_modbus(void);

/* 从 KV 重新加载两份配置并刷新内存副本（Modbus 写寄存器后调用） */
int app_config_reload(void);

/* 可写访问：修改字段后调用对应的 save，Modbus 从站回调使用 */
master_cfg_t *app_config_master_mut(void);
modbus_cfg_t *app_config_modbus_mut(void);

/* 保存到 KV；返回 0 成功 */
int app_config_save_master(void);
int app_config_save_modbus(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CONFIG_H */
