#ifndef APP_MASTER_H
#define APP_MASTER_H

#include <stdint.h>

/*
 * app_master.h - PC shell 接入 IoT-DMP 平台（src/master）的演示命令
 *
 * 注册命令：
 *   master [host] [port] [seconds]
 *       连接平台、订阅 7 个下行主题、上报状态/属性，并轮询下行
 *       （默认 47.114.32.128:1883，轮询 60 秒）。
 *
 * 与 f407ve 版本的区别：直接使用 PC 的 BSD socket（src/net），
 * 不依赖 ML307。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 master 命令（不访问网络） */
void app_master_register(void);

/*
 * app_master_start - 应用启动时接入平台
 *
 * 使用 app_config 中的 master 参数（host/port/device_id/model_id/secret），
 * 连接并订阅 7 个下行主题；不注册演示回调，下行交给
 * gateway_uplink_attach() 挂载的 fallback 处理。
 *
 * 返回 0 表示连接成功；失败后仍可调用 app_master_tick()，内部会自动重连。
 */
int app_master_start(void);

/*
 * app_master_tick - 推进平台收发（心跳/下行/断线重连）
 *
 * 必须与 app_master_start 在同一任务上下文调用。返回 NET_* 或 0。
 */
int app_master_tick(uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* APP_MASTER_H */
