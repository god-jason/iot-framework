/*
 * gateway.h - 采集网关主入口（全局单例）
 *
 * 分层：
 *   gateway_master  主站（协议实例 + 设备集合）
 *   gateway_dev     设备（model 指针 + values 值表）
 *   gateway_uplink  上报组包 + master 上下行
 *   gateway.c       加载流程、采集任务、状态与便捷接口
 *
 * 物模型由 src/thing 的全局注册表管理（thing_model_find），
 * 串口/网络字节流由应用层创建后传给 gateway_master_create。
 */

#ifndef GATEWAY_H
#define GATEWAY_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_config.h"
#include "thing.h"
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

/* ============================== 配置 & Loader ============================== */

/*
 * Loader callback：核心层只依赖 var_t 中间表示。
 *
 *   links_loader     创建字节流与主站（gateway_master_create）
 *   devices_loader   注册物模型并挂载设备（gateway_dev_load / attach）
 *   model_loader     保留字段，当前加载流程不再调用
 */
typedef int  (*gateway_links_loader_fn)(void *user);
typedef int  (*gateway_devices_loader_fn)(void *user);
typedef thing_model_t *(*gateway_model_loader_fn)(const char *product_id,
                                                  void *user);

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
