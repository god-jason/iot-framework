#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - PC Shell 的 Modbus 初始化
 *
 * 库已改为 RTU-only，原 Modbus TCP 从站示例已移除。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 Modbus 协议模块 */
void app_modbus_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_H */
