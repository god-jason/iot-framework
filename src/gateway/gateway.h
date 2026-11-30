/*
 * gateway.h - 采集网关主入口（全局单例）
 *
 * 分层：
 *   gw_poll    采集调度（遍历主站/设备，周期/退避）
 *   gw_uplink  上报组包 + master 上下行
 *   gw_master  主站（一条链路 + vec_t<dev> 设备表）—— 可多个
 *   gw_dev     设备（model 指针 + map values 值表）
 *   gw_thing   物模型全局池（map: model_id -> gw_model_t*）
 *   gw_link    UART/TCP -> stream_t 统一字节流
 *
 * 存储（MFS）：
 *   <dir>/devices.json           links（主站）+ devices 表
 *   <dir>/model/<model_id>.json  物模型
 */

#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>

#include "gw_config.h"
#include "gw_thing.h"
#include "gw_link.h"
#include "gw_master.h"
#include "gw_dev.h"
#include "gw_poll.h"
#include "gw_uplink.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 错误码 ============================== */

#define GW_OK            0
#define GW_ERR_PARAM    (-1)
#define GW_ERR_IO       (-2)
#define GW_ERR_JSON     (-3)
#define GW_ERR_LIMIT    (-4)
#define GW_ERR_MODEL    (-5)
#define GW_ERR_BUS      (-6)
#define GW_ERR_NODEV    (-7)

/* ============================== 生命周期 ============================== */

int  gw_init(const char *dir);
int  gw_load(void);
int  gw_write_sample(void);
int  gw_start(void);
void gw_stop(void);

/* JSON 入口（平台下发 / 单测） */
int  gw_load_devices_json(const char *json, uint32_t len);
int  gw_load_model_json(const char *model_id, const char *json, uint32_t len,
                        const char *dev_id);

/* ============================== 便捷入口 ============================== */

int  gw_poll_once(const char *dev_id);
int  gw_report(bool force);
void gw_mark_dirty(const char *dev_id, bool force);
int  gw_task_start(void);
void gw_task_stop(void);

const gw_dev_t *gw_find_dev(const char *id);
uint8_t         gw_online_count(void);
int             gw_status(char *buf, uint32_t cap);

/* 运行参数 */
const char *gw_dir(void);
uint32_t    gw_report_period_ms(void);
void        gw_set_report_period(uint32_t ms);
uint8_t     gw_report_max_points(void);
void        gw_set_report_max_points(uint8_t n);
bool        gw_loaded(void);

/* gw 调试命令注册 */
int  gw_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_H */
