/*
 * gw_poll.h - 采集调度
 *
 * 遍历所有主站下的设备，按各自的周期/退避到期执行；
 * 采样结果写入设备值表（dev->values），上报由 gw_uplink 消费。
 */

#ifndef GW_POLL_H
#define GW_POLL_H

#include <stdint.h>
#include <stdbool.h>

#include "gw_dev.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 立即采集：dev_id 为 NULL 时采集全部；返回在线设备数，<0 参数/链路错误 */
int  gw_poll_run(const char *dev_id);

/* 采集单个设备 */
void gw_poll_device(gw_dev_t *dev);

/* 采集任务 */
int  gw_poll_task_start(void);
void gw_poll_task_stop(void);

/* 标记待上报（force=true 时忽略变化阈值） */
void gw_poll_mark_dirty(const char *dev_id, bool force);

/* 多行文本状态，返回写入长度 */
int  gw_poll_status(char *buf, uint32_t cap);

#ifdef __cplusplus
}
#endif

#endif /* GW_POLL_H */
