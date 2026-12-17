#ifndef APP_DEVICE_H
#define APP_DEVICE_H

/*
 * app_device.h - 门信号输入与蜂鸣器
 *
 *   PA15 门开关输入（上拉，默认低电平 = 门开）
 *   PB12 蜂鸣器
 *
 * 蜂鸣器节奏：开机 3 声、按键短鸣、报警/跳闸/故障常鸣。
 * 继电器输出见 app_relay.h。
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化门输入与蜂鸣器，并创建 10ms 节拍任务（含开机提示音） */
void app_device_init(void);

/* 门开关状态：true = 门开 */
bool app_device_door_open(void);

/* 按键短鸣 */
void app_device_beep_key(void);

/* 报警常鸣（500ms 响 / 500ms 停） */
void app_device_set_alarm(bool on);

#ifdef __cplusplus
}
#endif

#endif /* APP_DEVICE_H */
