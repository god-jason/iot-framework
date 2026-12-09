/*
 * thing_device.h - 设备实体（可持久化 / JSON 映射部分）
 *
 * 只描述平台侧设备字段，不包含运行期状态（主站、模型、值表），
 * 便于通过 struct_json / struct_flatten 直接持久化。
 */

#ifndef THING_DEVICE_H
#define THING_DEVICE_H

#include <stdint.h>
#include <stdbool.h>

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 容量可编译期覆盖；默认与 gateway_config.h 保持一致 */
#ifndef DEVICE_ID_MAX
#define DEVICE_ID_MAX   32U
#endif
#ifndef DEVICE_EXTRA_MAX
#define DEVICE_EXTRA_MAX 32U
#endif
#ifndef DEVICE_DEFAULT_PERIOD
#define DEVICE_DEFAULT_PERIOD 5000U
#endif

/* 设备实体 */
#define DEVICE_FIELDS(X) \
    X(uint16, address, 1) \
    X(uint16, disabled, 0) \
    X(uint16, interval, DEVICE_DEFAULT_PERIOD) \
    X(string, id, "", DEVICE_ID_MAX) \
    X(string, link_id, "", DEVICE_ID_MAX) \
    X(string, platform_id, "", DEVICE_ID_MAX) \
    X(string, product_id, "", DEVICE_ID_MAX) \
    X(string, extra, "", DEVICE_EXTRA_MAX)
STRUCT_DEFINE(device_t, DEVICE_FIELDS)
#undef DEVICE_FIELDS

/* 设备数组（配置文件 devices 段）,直接保存在配置 0x0000FF00 */
#define DEVICES_FIELDS(X) \
    X(vec_obj, devices, device_t)
STRUCT_DEFINE(devices_t, DEVICES_FIELDS)
#undef DEVICES_FIELDS

#ifdef __cplusplus
}
#endif

#endif /* THING_DEVICE_H */
