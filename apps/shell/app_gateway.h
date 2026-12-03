#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - PC Shell 的采集网关服务
 *
 * 网关服务读取 <dir>/links.json、devices.json、{product_id}.json，
 * 建立连接、按周期轮询采集、并按配置上报。
 *
 * 注意：Modbus 库已改为 RTU-only，原本机 Modbus TCP 模拟设备已移除；
 *       links.json 中的链路需配置为 RTU。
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
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 网关配置目录（VFS 路径，对应当前目录下的 gw/） */
#define APP_GW_DIR            "/gw"

/* 启动网关服务 */
int  app_gateway_init(void);

/* 停止网关服务 */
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
