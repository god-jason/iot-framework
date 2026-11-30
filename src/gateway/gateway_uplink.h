/*
 * gateway_uplink.h - 平台上行与下行
 *
 * 上行：遍历主站/设备的 dirty 值，按设备组包发布到
 *       $thing/{device_id}/property/report
 * 下行：注册 master 兜底回调，处理 property/get 与 service/call
 */

#ifndef GATEWAY_UPLINK_H
#define GATEWAY_UPLINK_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 master 兜底回调（幂等） */
void gateway_uplink_attach(void);

/* 上报一轮：force=true 时忽略变化阈值；返回成功发布的设备数 */
int  gateway_uplink_report(bool force);

/* 生成某设备的上报载荷（不发送）；返回长度，<0 错误 */
int  gateway_uplink_build_json(const gateway_dev_t *dev, bool force, char *buf,
                          uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_UPLINK_H */
