#ifndef ML307_CMD_H
#define ML307_CMD_H

/*
 * ml307_cmd.h - ML307(4G) 模组命令
 *
 * 提供命令：
 *   ml307                完整测试：SIM -> ping -> http -> tcp -> mqtt
 *   sim                  ICCID / IMEI / IMSI / CSQ / 注册状态 / IP
 *   http [url]           HTTP GET
 *   net [host] [port]    TCP 连接/发送/接收
 *   mqtt [host] [port]   MQTT 连接/订阅/发布/接收
 *   ntp [server]         NTP 校时并写入 RTC
 *
 * 默认不注册命令：需要时由应用显式调用 ml307_cmd_register()。
 * 命令首次执行前需由应用调用 ml307_cmd_set_uart() 绑定串口句柄。
 */

#include "hal_uart.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 绑定模组串口（如 board_uart2()）；不访问硬件 */
void ml307_cmd_set_uart(hal_uart_t *uart);

/*
 * 惰性初始化 AT 引擎 / 模组握手 / PDP / net 后端。
 * 其它模块（如 master）在访问网络前应先调用本函数；已初始化时直接返回 0。
 * 返回 0 成功；-1 失败（含未绑定串口）。
 */
int ml307_cmd_ensure(void);

/* 注册本文件提供的命令（默认不注册；重复调用由 cmd_register 覆盖） */
void ml307_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* ML307_CMD_H */
