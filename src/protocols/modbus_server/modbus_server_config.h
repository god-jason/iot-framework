#ifndef MODBUS_SERVER_CONFIG_H
#define MODBUS_SERVER_CONFIG_H

/*
 * modbus_server_config.h - Modbus 从站设备配置
 *
 * 描述一路 RTU 从站的硬件与协议参数：串口号、从站地址、波特率、
 * 校验方式、字长、停止位、事务超时与帧间静默时间。
 *
 * 字段表供 src/storage/config 的 STRUCT_DEFINE 使用，可直接用 cfg 命令按 JSON
 * 读写；配置类型由应用在 app_main.c 的 app_config_init() 中用 CFG_REGISTER 注册，
 * 寄存器起始地址也在那里统一分配。
 */

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 配置键（寄存器地址由应用分配） */
#define MODBUS_SERVER_CFG_KEY       "modbus"

/* 取值范围：串口号 1 基（1 = UART1），默认串口 3 */
#define MODBUS_SERVER_UART_MIN      1U
#define MODBUS_SERVER_UART_MAX      8U
#define MODBUS_SERVER_UART_DEFAULT  3U
#define MODBUS_SERVER_ADDR_MIN      1U
#define MODBUS_SERVER_ADDR_MAX      247U

/* 校验方式（0=无 1=偶 2=奇，与 HAL_UART_PARITY_* 对齐） */
#define MODBUS_SERVER_PARITY_NONE   0U
#define MODBUS_SERVER_PARITY_EVEN   1U
#define MODBUS_SERVER_PARITY_ODD    2U

/* 字长（数据位） */
#define MODBUS_SERVER_WORDLEN_8     8U
#define MODBUS_SERVER_WORDLEN_9     9U

/* 停止位 */
#define MODBUS_SERVER_STOP_1        1U
#define MODBUS_SERVER_STOP_2        2U

/* 从站设备配置字段表 */
#define MODBUS_SERVER_CFG_FIELDS(X) \
    X(uint8,  uart,         MODBUS_SERVER_UART_DEFAULT) \
    X(uint8,  address,      1) \
    X(uint32, baudrate,     9600) \
    X(uint8,  parity,       MODBUS_SERVER_PARITY_NONE) \
    X(uint8,  word_length,  MODBUS_SERVER_WORDLEN_8) \
    X(uint8,  stop_bits,    MODBUS_SERVER_STOP_1) \
    X(uint16, timeout_ms,   500) \
    X(uint16, silent_ms,    4)

STRUCT_DEFINE(modbus_server_cfg_t, MODBUS_SERVER_CFG_FIELDS)

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_SERVER_CONFIG_H */
