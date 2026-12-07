#ifndef MODBUS_SERVER_DEFAULT_H
#define MODBUS_SERVER_DEFAULT_H

/*
 * modbus_server_default.h - 从站默认单例（配置 + UART + 接收任务）
 *
 * 在 modbus_server_t 之上提供一个"开箱即用"的默认实例（由调用方任务驱动）：
 *   modbus_server_default_init()  读取配置 MODBUS_SERVER_CFG_KEY、按参数
 *                                 打开 UART，并创建绑定该 UART 的实例；
 *   modbus_server_default_start() 标记为运行（不创建任务）；
 *   modbus_server_default_tick()  由调用方任务周期调用，完成收包/处理/应答；
 *   modbus_server_default_stop()  停止、销毁实例并关闭 UART；
 *   modbus_server_default_deinit() stop + 清除已加载配置。
 *
 * 寄存器映射：先取 modbus_server_default_instance()，再用
 * modbus_server_map_regs() / modbus_server_register_range() 等注册。
 * 配置类型需应用先用 CFG_REGISTER(MODBUS_SERVER_CFG_KEY, ...) 注册。
 */

#include <stdbool.h>

#include "modbus_server_config.h"
#include "modbus_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 读取配置并打开 UART，创建默认实例（可重复调用，已初始化时直接返回 0）。
 * 需在 config_init 之后调用。
 * 返回 0 成功；MODBUS_ERR_PARAM / MODBUS_ERR_TRANSPORT / MODBUS_ERR_NO_MEMORY。
 */
int  modbus_server_default_init(void);

/* 标记为运行（不创建任务，需调用方周期调用 tick）；未 init 返回 MODBUS_ERR_PARAM */
int  modbus_server_default_start(void);

/*
 * 驱动一次收发（收字节 -> 帧间静默判帧 -> 处理 -> 应答）。
 * 返回 0 无完整帧或已处理；MODBUS_ERR_TRANSPORT 读/写失败；
 * MODBUS_ERR_PARAM 未 start 或实例不可用。
 */
int  modbus_server_default_tick(void);

/* 停止接收任务、销毁实例并关闭 UART（可重复调用，配置保留） */
void modbus_server_default_stop(void);

/* 停止并清除已加载配置（再次使用需重新 init） */
void modbus_server_default_deinit(void);

/* 接收任务是否正在运行 */
bool modbus_server_default_running(void);

/* 最近一次 init 读取的配置；未 init 返回 NULL */
const modbus_server_cfg_t *modbus_server_default_config(void);

/* 默认实例指针（用于注册寄存器区间）；未 init 返回 NULL */
modbus_server_t *modbus_server_default_instance(void);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_SERVER_DEFAULT_H */
