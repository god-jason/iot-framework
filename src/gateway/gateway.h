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
 * 加载来源：
 *   - FS_ENABLE：VFS 根目录下的 JSON 文件
 *       links.json / devices.json / <product_id>.json
 *   - 其他：fkv 配置（links / devices 列表，物模型按 pid 作为键）
 */

#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_config.h"
#include "gateway_load.h"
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

/*
 * 网关总线/设备表串行锁：跨任务保护 Modbus 链路、设备值表与结构性修改。
 * 同一任务内可重入；网关内部函数已按需加锁，应用一般无需直接调用。
 */
void gateway_lock(void);
void gateway_unlock(void);

/* ============================== 生命周期 ============================== */

int  gateway_init(void);
int  gateway_load(void);        /* link + model + devices */
int  gateway_start(void);       /* 确保已加载，创建主站/设备并启动任务 */
int  gateway_stop(void);        /* 停止采集任务（等待真正退出，失败返回错误） */
void gateway_unload(void);      /* 停止并释放主站、设备、流与模型 */

/* ============================== 分项加载 ============================== */

/* 链路 / 物模型 / 设备加载接口见 gateway_load.h */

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
