#ifndef MODBUS_SERVER_SVC_H
#define MODBUS_SERVER_SVC_H

/*
 * modbus_server_svc.h - 从站单例服务（配置 + UART + 接收任务）
 *
 * 生命周期：
 *   modbus_server_init()  读取配置 MODBUS_SERVER_CFG_KEY、按参数打开 UART，
 *                         并创建绑定该 UART 流的单例实例；
 *   modbus_server_start() 创建接收任务，任务内周期调用 modbus_server_tick()；
 *   modbus_server_stop()  停止任务、销毁单例实例并关闭 UART；
 *   modbus_server_deinit() 在 stop 基础上清除已加载配置。
 *
 * 寄存器映射通过 modbus_server_instance() 取得单例后，使用
 * modbus_server_register_range() / modbus_server_unregister_range() 等注册。
 * 配置类型需应用先用 CFG_REGISTER(MODBUS_SERVER_CFG_KEY, ...) 注册。
 */

#include <stdbool.h>

#include "modbus_server_config.h"
#include "modbus_server_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 接收任务参数（编译期可覆盖） */
#ifndef MODBUS_SERVER_TASK_STACK
#define MODBUS_SERVER_TASK_STACK    1024U
#endif
#ifndef MODBUS_SERVER_TASK_PRIO
#define MODBUS_SERVER_TASK_PRIO     3U
#endif

/*
 * 读取配置并打开 UART，创建单例实例（可重复调用，已初始化时直接返回 0）。
 * 需在 config_init 与调度器启动之后调用。
 * 返回 0 成功；MODBUS_ERR_PARAM / MODBUS_ERR_TRANSPORT / MODBUS_ERR_NO_MEMORY。
 */
int  modbus_server_init(void);

/* 启动接收任务；未 init 或已在运行的处理见返回值。 */
int  modbus_server_start(void);

/* 停止接收任务、销毁单例实例并关闭 UART（可重复调用，配置保留）。 */
void modbus_server_stop(void);

/* 停止并清除已加载配置（再次使用需重新 init）。 */
void modbus_server_deinit(void);

/* 接收任务是否正在运行 */
bool modbus_server_running(void);

/* 最近一次 init 读取的配置；未 init 返回 NULL */
const modbus_server_cfg_t *modbus_server_config(void);

/* 单例实例指针（用于注册寄存器区间）；未 init 返回 NULL */
modbus_server_t *modbus_server_instance(void);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_SERVER_SVC_H */
