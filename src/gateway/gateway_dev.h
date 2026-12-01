/*
 * gateway_dev.h - 设备（从站）封装
 *
 * 设备挂在主站下（gateway_master_t->devs，vec_t 存放），持有：
 *   - 平台设备实体字段（id/sn/name/model_id/address）；
 *   - model 指针（同型号共享一份 gateway_model_t）；
 *   - values 值表（map：属性名 -> gateway_value_t，保存时间/值/质量/变化标记）。
 */

#ifndef GATEWAY_DEV_H
#define GATEWAY_DEV_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "map.h"
#include "gateway_config.h"
#include "gateway_thing.h"
#include "gateway_master.h"      /* gateway_master_t（设备归属主站） */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gateway_dev {
    char     id[GATEWAY_ID_MAX];
    char     name[GATEWAY_NAME_MAX];
    char     sn[GATEWAY_ID_MAX];
    char     product_id[GATEWAY_ID_MAX];   /* 产品 id（物模型文件名） */
    uint8_t  addr;                        /* Modbus 从站地址 */
    bool     disabled;
    uint32_t period_ms;                   /* 采集周期 */

    gateway_master_t       *master;        /* 所属主站（总线访问用） */
    gateway_model_t       *model;         /* 共享物模型 */
    map_t             values;             /* key -> gateway_value_t* */
    uint16_t          value_count;

    /* 运行期 */
    uint32_t next_due;
    uint8_t  fail;
    bool     online;
    uint32_t last_ok;
    uint32_t polls;
    uint32_t errors;
} gateway_dev_t;

/* 解析 devices[] 元素并追加到主站，返回设备指针（下一次 push 后失效） */
gateway_dev_t *gateway_dev_add(gateway_master_t *m, const var_t *obj);

/* 绑定物模型：建值表（每个属性一条），模型引用计数 +1 */
int  gateway_dev_bind(gateway_dev_t *dev, gateway_model_t *model);

/* 卸载：释放值表、解除模型引用 */
void gateway_dev_clear(gateway_dev_t *dev);

/* 全局查找（跨主站） */
gateway_dev_t *gateway_dev_find(const char *id);

/* 值表访问 */
gateway_value_t *gateway_dev_value(gateway_dev_t *dev, const char *key);
gateway_value_t *gateway_dev_value_ensure(gateway_dev_t *dev, const char *key);
void gateway_dev_value_update(gateway_dev_t *dev, const gateway_property_t *prop, float v,
                         uint32_t ts);
void gateway_dev_value_set_bad(gateway_dev_t *dev, const gateway_property_t *prop);
void gateway_dev_values_mark_bad(gateway_dev_t *dev);

/* 在线设备数（全局） */
uint8_t gateway_dev_online_count(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_DEV_H */
