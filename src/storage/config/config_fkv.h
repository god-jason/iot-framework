#ifndef CONFIG_FKV_H
#define CONFIG_FKV_H

/*
 * config_fkv.h - src/storage/config 的 fkv 存储后端
 *
 * 把配置项 flatten 后写入 src/storage/fkv 实例，读取时 unflatten 回 ros_mem 结构体。
 * 实例由应用/平台初始化（STM32 上通常是 boot_kv()）。
 */

#include "fkv.h"

#ifdef __cplusplus
extern "C" {
#endif

/* flatten 缓冲区上限（字节），需覆盖最长的配置结构体 */
#ifndef CONFIG_FKV_MAX_VALUE
#define CONFIG_FKV_MAX_VALUE    192U
#endif

/* 绑定 fkv 实例；kv 为空返回 -1，成功返回 0 */
int config_fkv_init(fkv_t *kv);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_FKV_H */
