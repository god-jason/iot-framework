#ifndef APP_MASTER_H
#define APP_MASTER_H

/*
 * app_master.h - STM32F103CBT6 平台接入参数（参考 f407ve app_master 精简版）
 *
 * f407ve 的 app_master 通过 roshell 命令完成 4G 拨号 + MQTT 连接 + 下行轮询；
 * 本应用为 52KB 精简固件（未编译 roshell / net / mqtt / ML307 驱动），
 * 因此这里只保留平台参数的初始化与校验，4G/MQTT 链路后续再接入。
 *
 * 平台参数定义见 src/master/master_config.h 的 master_cfg_t，
 * 由 app_config 负责 KV 持久化。
 */

#include "app_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 初始化平台接入参数：读取 app_config 中的 master_cfg_t，
 * 校验 host / device_id 非空并打印。返回 0 成功，-1 参数不可用。
 */
int app_master_init(void);

/* 当前使用的平台参数（app_master_init 之后有效） */
const master_cfg_t *app_master_config(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MASTER_H */
