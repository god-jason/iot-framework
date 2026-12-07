#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - PC Shell 的采集网关服务
 *
 * 网关服务读取 <dir>/links.json、devices.json、{pid}.json，
 * 建立连接、按周期轮询采集、并按配置上报。
 *
 * 启动时 app_gateway_init() 只启动采集任务，持续轮询。
 * 需要 Modbus 从站时，先运行外部模拟器：
 *     python files/modbus_slave.py
 * 网关通过 uart1（TCP 127.0.0.1:65501）连接它。
 *
 * 配置文件放在 PC 测试文件系统 files/（由 app_fs.c 挂载到 VFS 根 "/"），例如：
 *   files/links.json
 *   files/devices.json
 *   files/1.json
 *
 * 命令：
 *   gws start         启动网关服务（固定目录 = VFS 根）
 *   gws stop          停止网关服务
 *   gws status        网关状态概览
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 网关配置目录（VFS 路径，对应 PC 测试文件系统 files/） */
#define APP_GW_DIR            "/"

/* 启动网关服务 */
int  app_gateway_init(void);

/* 停止网关服务 */
void app_gateway_deinit(void);


/* 只启动网关服务 */
int  app_gateway_start(void);

/* 停止网关服务 */
void app_gateway_stop(void);

/* 网关服务是否在运行 */
bool app_gateway_running(void);

/* 注册 "gws" 命令 */
int  app_gateway_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
