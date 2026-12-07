#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - PC Shell 的 Modbus RTU 从站（走 hal_uart）
 *
 * 传输层：src/modbus_server 的默认单例——读配置 /cfg/modbus.json 打开串口
 *         （PC 上串口由 pc_uart 模拟为 TCP 端口，自适应"连接/监听"），
 *         RTU 定帧、功能码处理与应答都交给 modbus_server_tick。
 * 寄存器映射：整段保持寄存器挂读/写回调，按 src/config 注册项的
 *         register_address + size 命中配置结构体；写入后立即回存
 *         /cfg/<key>.json，所以用 Modbus 写参数即可看到配置文件变化。
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 读配置、打开串口、注册配置寄存器区并启动接收任务 */
void app_modbus_init(void);

/* RTU 从站是否在运行 */
bool app_modbus_running(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_H */
