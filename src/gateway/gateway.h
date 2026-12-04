/*
 * gateway.h - 采集网关主入口（全局单例）
 *
 * 职责：
 *   - 加载链路（link_t）、物模型、设备（device_t）；
 *   - 按链路创建字节流与主站（gateway_master_create）；
 *   - 把设备挂载到 link_id 对应的主站（gateway_master_attach）；
 *   - 周期采集与上报任务。
 *
 * 全局索引：
 *   s_masters : link_id -> gateway_master_t*
 *   s_devices : device_id -> gateway_dev_t*
 *
 * 加载来源由文件系统宏决定：
 *   FS_ENABLE 打开：links.json / devices.json / <product_id>.json
 *   否则：config 中的 gw.links / gw.devices / gw.model<id>
 */

#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_config.h"
#include "thing.h"
#include "thing_link.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_uplink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 错误码 ============================== */
#define GATEWAY_OK            0
#define GATEWAY_ERR_PARAM    (-1)
#define GATEWAY_ERR_IO       (-2)
#define GATEWAY_ERR_JSON     (-3)
#define GATEWAY_ERR_LIMIT    (-4)
#define GATEWAY_ERR_MODEL    (-5)
#define GATEWAY_ERR_BUS      (-6)
#define GATEWAY_ERR_NODEV    (-7)

/* ============================== 生命周期 ============================== */

int  gateway_init(void);
int  gateway_load(void);        /* link + model + devices */
int  gateway_start(void);       /* 确保已加载，创建主站/设备并启动任务 */
void gateway_stop(void);        /* 停止采集任务（保留已加载配置） */
void gateway_unload(void);      /* 停止并释放主站、设备、流与模型 */

/* ============================== 分项加载 ============================== */

/* 链路：每个 link 后续会创建一个主站 */
int  gateway_load_link(void);
int  gateway_load_link_json(const char *dir);
int  gateway_load_link_config(void);

/* 物模型：按 devices 中的 product_id 加载并注册 */
int  gateway_load_model(void);
int  gateway_load_model_json(const char *dir);
int  gateway_load_model_config(void);

/* 设备：解析后挂载到 link_id 对应的主站 */
int  gateway_load_devices(void);
int  gateway_load_devices_json(const char *dir);
int  gateway_load_devices_config(void);

/* ============================== 全局索引 ============================== */

gateway_master_t *gateway_master_find(const char *link_id);

gateway_dev_t *gateway_device_find(const char *id);
uint32_t       gateway_device_count(void);

/* 由 gateway_master_attach/detach 维护，通常无需直接调用 */
int  gateway_device_register(gateway_dev_t *dev);
void gateway_device_unregister(const char *id);

/* ============================== 便捷入口 ============================== */

int  gateway_poll_once(const char *dev_id);
int  gateway_report(bool force);
void gateway_mark_dirty(const char *dev_id, bool force);

const gateway_dev_t *gateway_find_dev(const char *id);
uint8_t gateway_online_count(void);
int     gateway_status(char *buf, uint32_t cap);

/* 运行参数 */
uint32_t    gateway_report_period_ms(void);
void        gateway_set_report_period(uint32_t ms);
uint8_t     gateway_report_max_points(void);
void        gateway_set_report_max_points(uint8_t n);
bool        gateway_loaded(void);

/* gw 调试命令注册 */
int  gateway_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_H */
