/*
 * gateway_load.h - 网关配置加载（链路 / 物模型 / 设备）
 *
 * 加载来源二选一：
 *   - FS_ENABLE：JSON 文件（links.json / devices.json / <product_id>.json）
 *   - 其他：fkv 配置（links / devices 列表，物模型按 pid 作为键）
 *
 * 主站创建需要字节流，由 gateway.c 负责；这里只维护解析结果，
 * 通过 gateway_load_link_count / gateway_load_link_at 供其遍历。
 */

#ifndef GATEWAY_LOAD_H
#define GATEWAY_LOAD_H

#include <stdint.h>

#include "gateway_config.h"
#include "thing.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 链路 ============================== */

int  gateway_load_link_json(const char *dir);
int  gateway_load_link_config(void);

#ifdef FS_ENABLE
#define gateway_load_link() gateway_load_link_json(GATEWAY_DEFAULT_DIR)
#else
#define gateway_load_link() gateway_load_link_config()
#endif

/* ============================== 物模型 ============================== */

/* 按 product_id 加载并注册（JSON 或 fkv 配置） */
int  gateway_load_model_json(const char *dir, const char *pid);
int  gateway_load_model_config(const char *pid);
#ifdef FS_ENABLE
#define gateway_load_model(pid) gateway_load_model_json(GATEWAY_DEFAULT_DIR, pid)
#else
#define gateway_load_model(pid) gateway_load_model_config(pid)
#endif

/* ============================== 设备 ============================== */

/* 解析后挂载到 link_id 对应的主站 */
int  gateway_load_devices_json(const char *dir);
int  gateway_load_devices_config(void);

#ifdef FS_ENABLE
#define gateway_load_devices() gateway_load_devices_json(GATEWAY_DEFAULT_DIR)
#else
#define gateway_load_devices() gateway_load_devices_config()
#endif

/* ============================== 已加载数据 ============================== */

/* 已解析的链路表（主站创建时遍历） */
uint32_t     gateway_load_link_count(void);
const link_t *gateway_load_link_at(uint32_t index);

/* 清空链路表（重载前调用） */
void gateway_load_reset(void);

/* 释放已加载物模型并反注册 */
void gateway_load_models_free(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_LOAD_H */
