#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - PC Shell 的采集网关服务
 *
 * 组成：
 *   1) 本机模拟设备：Modbus TCP 从站（默认 127.0.0.1:15020），
 *      寄存器值完全在代码里模拟（温度/湿度/电压/电流随时间变化）；
 *   2) 网关服务：读取 <dir>/links.json、devices.json、{product_id}.json，
 *      建立连接、按周期轮询采集、并按配置上报。
 *
 * 配置文件放在当前工作目录（由 app_fs.c 挂载到 VFS 根 "/"),例如：
 *   ./gw/links.json
 *   ./gw/devices.json
 *   ./gw/demo-meter.json
 *
 * 命令：
 *   gws start [dir]   启动网关服务（默认目录 /gw）
 *   gws stop          停止网关服务
 *   gws status        网关状态概览
 *   gws sim           打印模拟设备的寄存器
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 模拟设备端口（与 gw/links.json 里的 port 保持一致） */
#define APP_GW_SIM_PORT       15020U

/* 网关配置目录（VFS 路径，对应当前目录下的 gw/） */
#define APP_GW_DIR            "/gw"

/* 启动模拟设备 + 网关服务 */
int  app_gateway_init(void);

/* 停止网关服务与模拟设备 */
void app_gateway_deinit(void);


/* 只启动网关服务（dir 为 NULL 时用 APP_GW_DIR） */
int  app_gateway_start(const char *dir);

/* 停止网关服务 */
void app_gateway_stop(void);

/* 网关服务是否在运行 */
bool app_gateway_running(void);

/* 当前使用的配置目录 */
const char *app_gateway_dir(void);

/* 注册 "gws" 命令 */
int  app_gateway_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
