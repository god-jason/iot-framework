/*
 * gateway_poll.h - 采集调度
 *
 * 遍历所有主站下的设备，按各自的周期/退避到期执行；
 * 采样结果写入设备值表（dev->values），上报由 gateway_uplink 消费。
 */

#ifndef GATEWAY_POLL_H
#define GATEWAY_POLL_H

#include <stdint.h>
#include <stdbool.h>

#include "gateway_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 立即采集：dev_id 为 NULL 时采集全部；返回在线设备数，<0 参数/链路错误 */
int  gateway_poll_run(const char *dev_id);

/* 采集单个设备 */
void gateway_poll_device(gateway_dev_t *dev);

/* 采集任务 */
int  gateway_poll_task_start(void);
void gateway_poll_task_stop(void);

/* 标记待上报（force=true 时忽略变化阈值） */
void gateway_poll_mark_dirty(const char *dev_id, bool force);

/* 多行文本状态，返回写入长度 */
int  gateway_poll_status(char *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_POLL_H */
