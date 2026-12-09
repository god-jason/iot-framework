/*
 * gateway_master.h - 主站（协议实例 + 设备集合）
 *
 * 主站不再持有链路配置与 id：字节流由应用层创建后传入，
 * 协议实例由 protocol_create() 按名字创建。
 *
 * 每个主站持有：
 *   proto : 协议描述（静态常量）
 *   ctx   : 协议实例（如 modbus_master_t）
 *   io    : 字节流（应用层持有，主站不关闭）
 *   devs  : vec_t<gateway_dev_t*>（设备堆分配，gateway 的 s_devices 持有同一指针）
 */

#ifndef GATEWAY_MASTER_H
#define GATEWAY_MASTER_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "var.h"
#include "vec.h"
#include "protocol.h"
#include "thing.h"
#include "thing_device.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gateway_master {
    const protocol_t *proto;              /* 协议描述 */
    void             *ctx;                /* 协议实例 */
    stream_t         *io;                 /* 应用层提供的字节流 */
    vec_t             devs;               /* gateway_dev_t */
    uint32_t          polls;
    uint32_t          errors;
} gateway_master_t;

/* 主站表（全局单例） */
uint32_t          gateway_master_count(void);
gateway_master_t *gateway_master_at(uint32_t index);
void              gateway_master_reset(void);

/*
 * 创建主站：查找协议并创建实例。
 *   io       字节流，可为 NULL（由协议实例后续使用）
 *   protocol 协议名，如 "modbus"
 *   opts     协议私有配置（如 address/timeout_ms/gap_ms），可为 NULL
 * 失败返回 NULL。
 */
gateway_master_t *gateway_master_create(stream_t *io, const char *protocol,
                                        var_t *opts);

/* 销毁主站：清空设备、销毁协议实例并从主站表移除 */
void gateway_master_destroy(gateway_master_t *m);

/* 挂载/卸载设备（按 device_t 配置） */
int gateway_master_attach(gateway_master_t *m, const device_t *dev);
int gateway_master_detach(gateway_master_t *m, const char *dev_id);

/* 轮询：dev_id 为 NULL 等价于 poll_all */
int gateway_master_poll(gateway_master_t *m, const char *dev_id);
int gateway_master_poll_all(gateway_master_t *m);

/* 直接按设备指针轮询（调用方已持有设备时使用，免去按 id 再线性查找） */
struct gateway_device;
int gateway_master_poll_dev(gateway_master_t *m, struct gateway_device *dev);

/* 单属性读写：按物模型 key 定位寄存器并更新设备值表 */
int gateway_master_read(gateway_master_t *m, const char *dev_id,
                        const char *key, var_t *value);
int gateway_master_write(gateway_master_t *m, const char *dev_id,
                         const char *key, const var_t *value);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_MASTER_H */
