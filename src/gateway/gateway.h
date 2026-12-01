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

/* ============================== 配置 & Loader ============================== */

/*
 * Loader callback：核心层只依赖 var_t 中间表示，加载方式（JSON 文件 /
 * config 二进制 / 内存构造）由 app 层决定。
 *
 *   links_loader     加载连接/主站表：内部循环 gateway_master_add(var)
 *   devices_loader   加载设备表：内部 gateway_master_find() + gateway_dev_add(m, var)
 *   model_loader     给定 product_id，返回 gateway_model_t*（内部调
 *                   gateway_model_from_var 或从 config 构造）
 */
typedef int  (*gateway_links_loader_fn)(void *user);
typedef int  (*gateway_devices_loader_fn)(void *user);
typedef gateway_model_t *(*gateway_model_loader_fn)(const char *product_id, void *user);

/*
 * 网关初始化参数：把目录 + 三类 loader 一次性塞给 gateway_init，
 * 用完即走，核心层不保留对 ctx 的引用（只抄函数指针和 user 指针）。
 *
 * 所有字段都可以为 NULL / 0：
 *   dir           配置目录，NULL 时用 GATEWAY_DEFAULT_DIR
 *   links_loader  主站/连接表加载器
 *   devices_loader 设备表加载器
 *   model_loader  物模型加载器
 */
typedef struct {
    const char *dir;

    gateway_links_loader_fn   links_loader;
    void                     *links_user;
    gateway_devices_loader_fn devices_loader;
    void                     *devices_user;
    gateway_model_loader_fn   model_loader;
    void                     *model_user;
} gateway_config_t;

/* ============================== 生命周期 ============================== */

int  gateway_init(const gateway_config_t *cfg);
int  gateway_load(void);
int  gateway_start(void);
void gateway_stop(void);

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
