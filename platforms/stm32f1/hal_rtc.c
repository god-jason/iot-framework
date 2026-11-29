/*
 * hal_rtc.c - STM32F1 RTC 适配（纯寄存器）
 *
 * 时间源由板级 board_rtc.c 注册到 ros_rtc：
 *   - LSE 硬件 RTC 可用时用硬件计数器；
 *   - 否则退回 1Hz 软件计时。
 * 本文件把 ros_rtc / datetime 换算适配成 hal_rtc 接口，供 roshell 等组件使用。
 * F1 不支持闹钟，相关接口返回 HAL_NOT_SUPPORTED。
 */

#if defined(ROS_STM32_F1)

#include "hal_rtc.h"
#include "datetime.h"
#include "ros_rtc.h"

#include <stddef.h>

int hal_rtc_init(void)
{
    /* 时间源已由 board_rtc_init() 注册，无需额外初始化 */
    return HAL_OK;
}

int hal_rtc_deinit(void)
{
    /* 时间源归板级所有，这里不注销，避免 deinit 后时间接口失效 */
    return HAL_OK;
}

int hal_rtc_set_time(const hal_rtc_time_t *time)
{
    datetime_t dt;
    int64_t ts;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }

    dt.year = time->year;
    dt.month = time->month;
    dt.day = time->day;
    dt.hour = time->hour;
    dt.minute = time->minute;
    dt.second = time->second;
    dt.millisecond = 0U;
    dt.weekday = 0U;

    if (datetime_to_timestamp(&dt, &ts) != 0) {
        return HAL_INVALID_PARAM;
    }
    return (ros_rtc_set_timestamp((uint32_t)ts) == ROS_OK) ?
           HAL_OK : HAL_ERROR;
}

int hal_rtc_get_time(hal_rtc_time_t *time)
{
    datetime_t dt;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (timestamp_to_datetime((int64_t)ros_rtc_get_timestamp(), &dt) != 0) {
        return HAL_ERROR;
    }

    time->year = dt.year;
    time->month = dt.month;
    time->day = dt.day;
    time->hour = dt.hour;
    time->minute = dt.minute;
    time->second = dt.second;
    time->weekday = (uint8_t)(dt.weekday + 1U);     /* 0=周日 -> 1..7 */
    return HAL_OK;
}

int hal_rtc_get_timestamp(uint32_t *timestamp)
{
    if (timestamp == NULL) {
        return HAL_INVALID_PARAM;
    }
    *timestamp = ros_rtc_get_timestamp();
    return HAL_OK;
}

int hal_rtc_set_alarm(hal_rtc_alarm_e alarm,
                      const hal_rtc_alarm_config_t *config)
{
    (void)alarm;
    (void)config;
    return HAL_NOT_SUPPORTED;
}

int hal_rtc_disable_alarm(hal_rtc_alarm_e alarm)
{
    (void)alarm;
    return HAL_NOT_SUPPORTED;
}

#endif /* ROS_STM32_F1 */
