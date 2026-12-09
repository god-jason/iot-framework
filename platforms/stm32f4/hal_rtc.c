/*
 * hal_rtc.c - STM32F4 RTC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

static RTC_HandleTypeDef s_stm32_rtc;
static bool s_stm32_rtc_ready;
static hal_rtc_alarm_callback_t s_stm32_rtc_alarm_cb[2];
static void *s_stm32_rtc_alarm_user[2];

/*
 * 公历日期转 Unix 天数（1970-01-01 为 0），Howard Hinnant 算法。
 * 参数：year 为四位年份，month 为 1..12，day 为 1..31。
 * 返回：相对 1970-01-01 的天数（可为负）。
 * 说明：用 400 年周期（era）消除闰年规则的分支，避免逐月累加查表；
 *       仅做整数运算，适合无 FPU / 空间受限的 MCU。
 */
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

/*
 * 初始化 RTC（24 小时制，LSE 32768Hz 下的 1Hz 更新）。
 * 返回：HAL_OK；重复调用直接返回 HAL_OK；Cube 初始化失败返回 HAL_ERROR。
 * 分频：异步 0x7F、同步 0xFF，即 (127+1)*(255+1)=32768，得到 1Hz 日历时钟；
 *       若改用 LSI 作为 RTC 时钟，需按 LSI 实际频率重新计算分频值。
 * 前提：RTC 在备份域，需先使能 PWR 时钟、选好 RTC 时钟源并（首次）解锁
 *       备份域写保护；这些由用户的 RCC 初始化完成，HAL_RTC_Init 只写寄存器。
 * 说明：RTC 由 VBAT 供电时主电源掉电仍继续走时；输出引脚被禁用。
 */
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

/*
 * 关闭 RTC 并清空闹钟回调登记。
 * 返回：HAL_OK；未初始化返回 HAL_NOT_READY。
 * 注意：DeInit 会关闭 RTC 时钟源，若希望掉电继续走时必须避免调用；
 *       重新 init 后日历计数值会被复位。
 */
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

/*
 * 设置日期时间（BCD 寄存器按 BIN 格式写入）。
 * 参数：time->year 用四位年份，内部只取低两位存进 RTC 的 YT/YU；
 *       weekday 为 1..7，越界时按 1 处理。
 * 返回：HAL_OK；指针为空返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 * 时序：先写时间再写日期，两次写都会各自触发影子寄存器同步（约 2 个 RTCCLK），
 *       连续调用时需留出同步时间。
 */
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

/*
 * 读取当前日期时间。
 * 返回：HAL_OK；指针为空返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 * 硬件约束：必须先读 TR（时间）再读 DR（日期）。读 TR 会锁住影子寄存器，
 *       直到读 DR 才解锁，否则日历不会更新（F4 的已知行为）。
 * 年份：RTC 只存两位，这里统一按 2000+YY 还原。
 */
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

/*
 * 设置闹钟 A/B（中断方式），并登记回调。
 * 参数：alarm 选择 A/B；config->time 为闹钟时刻；callback/user_data 用于
 *       中断回调（可为 NULL）。
 * 返回：HAL_OK；参数非法返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 * 硬件：AlarmMask=NONE 表示时分秒全部参与比较，日期字段也参与比较，
 *       而这里固定 Date=1，因此实际只在“每月 1 日 + 匹配时刻”触发；
 *       亚秒屏蔽位全开，即忽略亚秒计数。
 * 中断：需用户使能 RTC_Alarm_IRQn 并在其中调用
 *       ros_stm32_rtc_alarm_irq_handler()。
 */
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

/*
 * 关闭指定闹钟并注销回调。
 * 返回：Cube 状态映射后的结果；参数非法返回 HAL_INVALID_PARAM；
 *       未初始化返回 HAL_NOT_READY。
 */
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

/*
 * 把当前 RTC 时间换算成 Unix 时间戳（秒，UTC，不含时区）。
 * 返回：HAL_OK；timestamp 为空返回 HAL_INVALID_PARAM；
 *       读取 RTC 失败/未初始化返回 HAL_NOT_READY。
 * 说明：结果写入 32 位无符号数，2038-01-19 之后溢出回绕。
 */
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

/*
 * 闹钟中断服务：处理标志并按闹钟源派发已登记的回调。
 * 返回：无。
 * 实现要点：必须在调用 HAL_RTC_AlarmIRQHandler 之前先读出 ALRAF/ALRBF，
 *       因为 HAL 会清除标志；这里先缓存再交给 HAL 处理，避免漏判。
 * 约束：回调运行在中断上下文，禁止阻塞调用；未登记回调时静默忽略。
 */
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


#endif /* ROS_STM32_F4 */
