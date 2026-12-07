#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - PC Shell 的 Modbus TCP 从站
 *
 * 传输层由本模块基于 src/net 实现（监听/多主站/MBAP 组帧）；
 * 寄存器映射按 src/config 注册项的 register_address + size 命中配置结构体。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化平台协议并启动 TCP 从站（默认 502） */
void app_modbus_init(void);

/* 启动/停止 TCP 从站；port 为 0 时使用默认 502 */
int  app_modbus_server_start(uint16_t port);
void app_modbus_server_stop(void);
bool app_modbus_server_running(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_H */
