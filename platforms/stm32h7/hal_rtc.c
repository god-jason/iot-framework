/*
 * hal_rtc.c - STM32H7 RTC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* RTC 为单实例外设：所有接口共享同一 Cube 句柄与就绪标志。
 * 两路闹钟(A/B)的回调与用户数据分开保存，索引 0 对应 ALARM_A、1 对应 ALARM_B；
 * 回调在 RTC 中断上下文执行，必须保持短小。 */
static RTC_HandleTypeDef s_stm32_rtc;
static bool s_stm32_rtc_ready;
static hal_rtc_alarm_callback_t s_stm32_rtc_alarm_cb[2];
static void *s_stm32_rtc_alarm_user[2];

/* 公历日期转“1970-01-01 起的天数”（Howard Hinnant 算法）。
 * 通过把 3 月当作一年起点（month<=2 时年份减 1）把闰日放到年末，从而把
 * 每月天数变成固定表达式，避免查表与分支。
 * 采用前推格里高利历（proleptic Gregorian），不处理 1582 年之前的历法差异，
 * 也不计闰秒——RTC 本身按 24h×60×60 计数，两者口径一致。
 * 返回可为负的天数（1970 年之前），由调用方决定如何截断。 */
static int64_t stm32_days_from_civil(int32_t year, uint32_t month, uint32_t day)
{
    int32_t era;
    int32_t adjusted_month;
    uint32_t year_of_era;
    uint32_t day_of_year;
    uint32_t day_of_era;

    year -= (month <= 2U) ? 1 : 0;
    era = (year >= 0 ? year : year - 399) / 400;
    year_of_era = (uint32_t)(year - era * 400);
    adjusted_month = (int32_t)month + ((month > 2U) ? -3 : 9);
    day_of_year = (uint32_t)((153 * adjusted_month + 2) / 5) + day - 1U;
    day_of_era = year_of_era * 365U + year_of_era / 4U -
                 year_of_era / 100U + day_of_year;
    return (int64_t)era * 146097 + (int64_t)day_of_era - 719468;
}

/* 初始化 RTC：24 小时制，异步预分频 0x7F(128)、同步预分频 0xFF(256)，
 * 二者相乘为 32768，即 32.768kHz 时钟下得到 1Hz 的日历节拍。
 * 前提：RCC 已选择 RTC 时钟源（LSE 32.768kHz 或 LSI）并使能后备域访问；
 * 用 LSI 时精度仅约 ±5%，不适合长时间授时。
 * 输出引脚关闭（OutPut=DISABLE），需要校准输出时由板级另配。
 * 初始化是幂等的：已就绪时直接返回 HAL_OK。
 * 返回 HAL_OK / HAL_ERROR（HAL_RTC_Init 失败）。 */
int hal_rtc_init(void)
{
    if (s_stm32_rtc_ready) {
        return HAL_OK;
    }

    memset(&s_stm32_rtc, 0, sizeof(s_stm32_rtc));
    s_stm32_rtc.Instance = RTC;
    s_stm32_rtc.Init.HourFormat = RTC_HOURFORMAT_24;
    s_stm32_rtc.Init.AsynchPrediv = 0x7FU;
    s_stm32_rtc.Init.SynchPrediv = 0xFFU;
    s_stm32_rtc.Init.OutPut = RTC_OUTPUT_DISABLE;
    s_stm32_rtc.Init.OutPutPolarity = RTC_OUTPUT_POLARITY_HIGH;
    s_stm32_rtc.Init.OutPutType = RTC_OUTPUT_TYPE_OPENDRAIN;

    if (HAL_RTC_Init(&s_stm32_rtc) != HAL_OK) {
        return HAL_ERROR;
    }

    s_stm32_rtc_ready = true;
    return HAL_OK;
}

/* 关闭 RTC 并清除两路闹钟的回调登记，防止 DeInit 后仍有悬空函数指针被调用。
 * 返回 HAL_OK / HAL_NOT_READY。 */
int hal_rtc_deinit(void)
{
    if (!s_stm32_rtc_ready) {
        return HAL_NOT_READY;
    }
    (void)HAL_RTC_DeInit(&s_stm32_rtc);
    s_stm32_rtc_ready = false;
    s_stm32_rtc_alarm_cb[0] = NULL;
    s_stm32_rtc_alarm_cb[1] = NULL;
    s_stm32_rtc_alarm_user[0] = NULL;
    s_stm32_rtc_alarm_user[1] = NULL;
    return HAL_OK;
}

/* 设置日期时间。按二进制格式写入（不是 BCD），HAL 内部完成 BCD 转换。
 * Year 仅 0~99，硬件只保存 2 位年，读取时统一按 2000+年 解释；
 * weekday 不在 1~7 时钳位为 1，避免写入非法值导致日历异常。
 * 时序：先写时间再写日期；H7 的日历寄存器由影子寄存器同步，写入后会等待
 * 若干个 RTCCLK 周期才生效，期间若立即读取可能仍得到旧值。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR。 */
int hal_rtc_set_time(const hal_rtc_time_t *time)
{
    RTC_TimeTypeDef rtc_time;
    RTC_DateTypeDef rtc_date;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!s_stm32_rtc_ready) {
        return HAL_NOT_READY;
    }

    memset(&rtc_time, 0, sizeof(rtc_time));
    rtc_time.Hours = time->hour;
    rtc_time.Minutes = time->minute;
    rtc_time.Seconds = time->second;

    if (HAL_RTC_SetTime(&s_stm32_rtc, &rtc_time, RTC_FORMAT_BIN) != HAL_OK) {
        return HAL_ERROR;
    }

    memset(&rtc_date, 0, sizeof(rtc_date));
    rtc_date.WeekDay = (time->weekday >= 1U && time->weekday <= 7U) ?
                       time->weekday : 1U;
    rtc_date.Month = time->month;
    rtc_date.Date = time->day;
    rtc_date.Year = (uint8_t)(time->year % 100U);

    if (HAL_RTC_SetDate(&s_stm32_rtc, &rtc_date, RTC_FORMAT_BIN) != HAL_OK) {
        return HAL_ERROR;
    }
    return HAL_OK;
}

/* 读取日期时间。必须先读时间寄存器再读日期寄存器：读 TR 会锁存日期影子
 * 寄存器，只有读 DR 后才解锁，顺序颠倒会读到跨秒的混合值。
 * 年份按 2000+ 两位年还原，因此本实现的时间范围是 2000~2099。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR。 */
int hal_rtc_get_time(hal_rtc_time_t *time)
{
    RTC_TimeTypeDef rtc_time;
    RTC_DateTypeDef rtc_date;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!s_stm32_rtc_ready) {
        return HAL_NOT_READY;
    }

    memset(&rtc_time, 0, sizeof(rtc_time));
    memset(&rtc_date, 0, sizeof(rtc_date));
    if (HAL_RTC_GetTime(&s_stm32_rtc, &rtc_time, RTC_FORMAT_BIN) != HAL_OK) {
        return HAL_ERROR;
    }
    if (HAL_RTC_GetDate(&s_stm32_rtc, &rtc_date, RTC_FORMAT_BIN) != HAL_OK) {
        return HAL_ERROR;
    }

    time->year = (uint16_t)(2000U + rtc_date.Year);
    time->month = rtc_date.Month;
    time->day = rtc_date.Date;
    time->weekday = rtc_date.WeekDay;
    time->hour = rtc_time.Hours;
    time->minute = rtc_time.Minutes;
    time->second = rtc_time.Seconds;
    return HAL_OK;
}

/* 设置闹钟 A/B 并使能其硬件中断（HAL_RTC_SetAlarm_IT），同时登记回调。
 * 掩码说明：AlarmMask = NONE 表示时/分/秒与日期(星期)字段全部参与比较；
 * 这里 AlarmDateWeekDaySel 选 DATE 且日期写死为 1，所以该闹钟实际只在
 * 每月 1 号的指定时分秒触发，并非“每天定时”。需要每日触发时必须把
 * 日期位加入掩码（如 RTC_ALARMMASK_DATEWEEKDAY）。
 * 前提：EXTI17（RTC Alarms）已在板级使能并映射到 NVIC，否则中断不会到达
 * ros_stm32_rtc_alarm_irq_handler()。
 * 亚秒掩码固定为 ALL，即不比较亚秒寄存器，避免亚秒计数抖动导致漏触发。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR。 */
int hal_rtc_set_alarm(hal_rtc_alarm_e alarm,
                                 const hal_rtc_alarm_config_t *config)
{
    RTC_AlarmTypeDef rtc_alarm;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!s_stm32_rtc_ready) {
        return HAL_NOT_READY;
    }
    if ((alarm != HAL_RTC_ALARM_A) && (alarm != HAL_RTC_ALARM_B)) {
        return HAL_INVALID_PARAM;
    }

    memset(&rtc_alarm, 0, sizeof(rtc_alarm));
    rtc_alarm.AlarmTime.Hours = config->time.hour;
    rtc_alarm.AlarmTime.Minutes = config->time.minute;
    rtc_alarm.AlarmTime.Seconds = config->time.second;
    rtc_alarm.AlarmMask = RTC_ALARMMASK_NONE;
    rtc_alarm.AlarmSubSecondMask = RTC_ALARMSUBSECONDMASK_ALL;
    rtc_alarm.AlarmDateWeekDaySel = RTC_ALARMDATEWEEKDAYSEL_DATE;
    rtc_alarm.AlarmDateWeekDay = 1U;
    rtc_alarm.Alarm = (alarm == HAL_RTC_ALARM_A) ?
                      RTC_ALARM_A : RTC_ALARM_B;

    if (HAL_RTC_SetAlarm_IT(&s_stm32_rtc, &rtc_alarm, RTC_FORMAT_BIN) != HAL_OK) {
        return HAL_ERROR;
    }

    s_stm32_rtc_alarm_cb[(alarm == HAL_RTC_ALARM_A) ? 0 : 1] = config->callback;
    s_stm32_rtc_alarm_user[(alarm == HAL_RTC_ALARM_A) ? 0 : 1] = config->user_data;
    return HAL_OK;
}

/* 关闭指定闹钟并使能位清零，同时注销回调（避免关闭后仍被派发）。
 * 返回 HAL_OK / HAL_NOT_READY / HAL_INVALID_PARAM / ros_cube_status() 映射码。 */
int hal_rtc_disable_alarm(hal_rtc_alarm_e alarm)
{
    if (!s_stm32_rtc_ready) {
        return HAL_NOT_READY;
    }
    if ((alarm != HAL_RTC_ALARM_A) && (alarm != HAL_RTC_ALARM_B)) {
        return HAL_INVALID_PARAM;
    }

    s_stm32_rtc_alarm_cb[(alarm == HAL_RTC_ALARM_A) ? 0 : 1] = NULL;
    s_stm32_rtc_alarm_user[(alarm == HAL_RTC_ALARM_A) ? 0 : 1] = NULL;
    return ros_cube_status(HAL_RTC_DeactivateAlarm(
        &s_stm32_rtc, (alarm == HAL_RTC_ALARM_A) ? RTC_ALARM_A : RTC_ALARM_B));
}

/* 把 RTC 当前时间换算为 Unix 时间戳（自 1970-01-01 00:00:00 UTC 的秒数）。
 * 结果用 uint32 承载，只能表示到 2106-02-07；早于 1970 的时间为负会被
 * 截断成很大的整数，调用方若需要更宽范围应改用 64 位时间。
 * 不做时区换算，返回值按 UTC 语义使用。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY（取时间失败）。 */
int hal_rtc_get_timestamp(uint32_t *timestamp)
{
    hal_rtc_time_t time;
    int64_t days;
    int64_t seconds;

    if (timestamp == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (hal_rtc_get_time(&time) != HAL_OK) {
        return HAL_NOT_READY;
    }

    days = stm32_days_from_civil((int32_t)time.year, time.month, time.day);
    seconds = days * 86400 + (int64_t)time.hour * 3600 +
              (int64_t)time.minute * 60 + time.second;
    *timestamp = (uint32_t)seconds;
    return HAL_OK;
}

/* RTC 闹钟中断服务例程，供 RTC_Alarm_IRQHandler 转发调用。
 * 关键顺序：必须在 HAL_RTC_AlarmIRQHandler() 之前采样 ALRAF/ALRBF——
 * HAL 处理函数会清除标志位，若之后再读会永远得到“无事件”。
 * HAL 处理内部还会调用弱定义的 HAL_RTC_AlarmAEventCallback，本层不使用它，
 * 而是在这里按采样的标志分发到注册的公共回调。
 * 在中断上下文执行，回调实现必须短小且不可阻塞。 */
void ros_stm32_rtc_alarm_irq_handler(void)
{
    bool alarm_a;
    bool alarm_b;

    if (!s_stm32_rtc_ready) {
        return;
    }

    alarm_a = (__HAL_RTC_ALARM_GET_FLAG(&s_stm32_rtc, RTC_FLAG_ALRAF) != RESET);
    alarm_b = (__HAL_RTC_ALARM_GET_FLAG(&s_stm32_rtc, RTC_FLAG_ALRBF) != RESET);
    HAL_RTC_AlarmIRQHandler(&s_stm32_rtc);

    if (alarm_a && (s_stm32_rtc_alarm_cb[0] != NULL)) {
        s_stm32_rtc_alarm_cb[0](HAL_RTC_ALARM_A, s_stm32_rtc_alarm_user[0]);
    }
    if (alarm_b && (s_stm32_rtc_alarm_cb[1] != NULL)) {
        s_stm32_rtc_alarm_cb[1](HAL_RTC_ALARM_B, s_stm32_rtc_alarm_user[1]);
    }
}


#endif /* ROS_STM32_H7 */
