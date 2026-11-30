/*
 * gateway.h - 采集网关主入口（全局单例）
 *
 * 分层：
 *   gateway_poll    采集调度（遍历主站/设备，周期/退避）
 *   gateway_uplink  上报组包 + master 上下行
 *   gateway_master  主站（一条链路 + vec_t<dev> 设备表）—— 可多个
 *   gateway_dev     设备（model 指针 + map values 值表）
 *   gateway_thing   物模型全局池（map: model_id -> gateway_model_t*）
 *   gateway_link    UART/TCP -> stream_t 统一字节流
 *
 * 存储（MFS）：
 *   <dir>/links.json            连接表（tcp / serial）
 *   <dir>/devices.json          设备表（id / product_id / link_id / address）
 *   <dir>/{product_id}.json     物模型（属性表，pollers 可省略）
 */

#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_config.h"
#include "gateway_thing.h"
#include "gateway_link.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_poll.h"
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

int  gateway_init(const char *dir);
int  gateway_load(void);
int  gateway_write_sample(void);
int  gateway_start(void);
void gateway_stop(void);

/*
 * JSON 入口（平台下发 / 单测直接给文本）：
 *   links.json         顶层数组，每个元素一条连接（tcp / serial）
 *   devices.json       顶层数组，每个元素一台设备（product_id 指向物模型）
 *   {product_id}.json  物模型（属性表，可省略 pollers 由网关自动生成）
 */
int  gateway_load_links_json(const char *json, uint32_t len);
int  gateway_load_devices_json(const char *json, uint32_t len);
int  gateway_load_model_json(const char *product_id, const char *json,
                             uint32_t len, const char *dev_id);

/* 文件入口：内部走 var_json_file（读文件 + var 解析），path 走 VFS */
int  gateway_load_links_file(const char *path);
int  gateway_load_devices_file(const char *path);
int  gateway_load_model_file(const char *product_id, const char *path,
                             const char *dev_id);

/* ============================== 便捷入口 ============================== */

int  gateway_poll_once(const char *dev_id);
int  gateway_report(bool force);
void gateway_mark_dirty(const char *dev_id, bool force);
int  gateway_task_start(void);
void gateway_task_stop(void);

const gateway_dev_t *gateway_find_dev(const char *id);
uint8_t         gateway_online_count(void);
int             gateway_status(char *buf, uint32_t cap);

/* 运行参数 */
const char *gateway_dir(void);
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
