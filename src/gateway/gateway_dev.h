/*
 * gateway_dev.h - 设备（从站）封装
 *
 * 设备挂载在主站下，持有：
 *   - 平台设备实体 device_t；
 *   - 物模型指针 thing_model_t（全局注册表 thing_model_find）；
 *   - 值表 map：属性 key -> value_t*。
 */

#ifndef GATEWAY_DEV_H
#define GATEWAY_DEV_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "map.h"
#include "vec.h"
#include "thing.h"
#include "thing_device.h"
#include "gateway_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gateway_device {
    device_t           base;        /* id/product_id/address/disabled/interval/... */
    gateway_master_t  *master;      /* 所属主站 */
    thing_model_t     *model;       /* 全局物模型 */
    map_t              values;      /* key -> value_t* */
    uint16_t           value_count;

    /* 运行期 */
    uint32_t next_due;
    uint8_t  fail;
    bool     online;
    uint32_t last_ok;
    uint32_t polls;
    uint32_t errors;
} gateway_device_t;

typedef gateway_device_t gateway_dev_t;

/*
 * 初始化设备运行期字段（值表、模型、在线状态）。
 * 调用前 dev->base 必须已填好，其余字段清零。
 */
int gateway_dev_init(gateway_dev_t *dev, gateway_master_t *master);

/*
 * 加载设备列表：vec_t<device_t>，逐台挂到第一个主站。
 * 返回 GATEWAY_OK；无主站或挂载失败返回错误码。
 */
int gateway_dev_load(vec_t *devices);

/* 按 id 在主站内查找设备 */
gateway_dev_t *gateway_dev_find(gateway_master_t *m, const char *id);

/* 全局按 id 查找设备（跨主站） */
gateway_dev_t *gateway_dev_find_global(const char *id);

/* 便捷封装：轮询/读写指定属性 */
int gateway_dev_poll(gateway_dev_t *dev);
int gateway_dev_read(gateway_dev_t *dev, const char *key, var_t *value);
int gateway_dev_write(gateway_dev_t *dev, const char *key, const var_t *value);

/* 卸载：释放值表并清零 */
void gateway_dev_clear(gateway_dev_t *dev);

/* 值表访问 */
value_t *gateway_dev_value(gateway_dev_t *dev, const char *key);
value_t *gateway_dev_value_ensure(gateway_dev_t *dev, const char *key);
void gateway_dev_value_update(gateway_dev_t *dev, const thing_property_t *prop,
                              float v, uint32_t ts);
void gateway_dev_value_set_bad(gateway_dev_t *dev, const thing_property_t *prop);
void gateway_dev_values_mark_bad(gateway_dev_t *dev);

/* 在线设备数（全局） */
uint8_t gateway_dev_online_count(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_DEV_H */
