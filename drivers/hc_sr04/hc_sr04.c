#include "hc_sr04.h"
#include "ros.h"
#include "common.h"

#define HC_SR04_TAG "hc_sr04"

/*
 * 校验 HC-SR04 句柄是否已初始化。
 * handle：驱动句柄。
 * 返回 HAL_OK；句柄为空或未初始化 HAL_INVALID_PARAM。
 */
static int hc_sr04_check(const hc_sr04_handle_t *handle)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 等待 ECHO 到达指定电平，超时返回 HAL_TIMEOUT；等待期间按 1us 递增计时 */
static int hc_sr04_wait_level(const hc_sr04_handle_t *handle, int level,
                             uint32_t timeout_us, uint32_t *waited_us)
{
    uint32_t waited = 0U;

    for (;;) {
        int value = hal_gpio_read_level(handle->echo);

        if (value < 0) {
            return (int)HAL_IO_ERROR;
        }
        if (value == level) {
            if (waited_us != NULL) {
                *waited_us = waited;
            }
            return HAL_OK;
        }
        if (waited >= timeout_us) {
            return (int)HAL_TIMEOUT;
        }
        hal_delay_us(1);          /* 1us 步进；用 ros_sleep_ms 会让距离放大 1000 倍 */
        waited++;
    }
}

/*
 * 初始化 HC-SR04：TRIG 配置为低电平输出，ECHO 配置为下拉输入，
 * 默认回响超时 HC_SR04_TIMEOUT_DEFAULT_US（30ms）。
 * handle：驱动句柄；trig/echo：引脚，不能为 0 且不能相同。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；GPIO 配置失败 HAL_IO_ERROR。
 */
int hc_sr04_init(hc_sr04_handle_t *handle, uint16_t trig, uint16_t echo)
{
    if (handle == NULL || trig == 0U || echo == 0U || trig == echo) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->trig = trig;
    handle->echo = echo;
    handle->timeout_us = HC_SR04_TIMEOUT_DEFAULT_US;
    handle->initialized = false;

    if (hal_gpio_config_output(trig, HAL_GPIO_LOW) != HAL_OK) {
        LOG_ERROR(HC_SR04_TAG, "trig gpio init failed");
        return (int)HAL_IO_ERROR;
    }
    if (hal_gpio_config_input(echo, HAL_GPIO_PULLDOWN) != HAL_OK) {
        LOG_ERROR(HC_SR04_TAG, "echo gpio init failed");
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO(HC_SR04_TAG, "init ok");
    return HAL_OK;
}

/*
 * 反初始化 HC-SR04：TRIG 拉低并清除初始化标志。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM。
 */
int hc_sr04_deinit(hc_sr04_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->trig != 0U) {
        (void)hal_gpio_write(handle->trig, HAL_GPIO_LOW);
    }
    handle->initialized = false;
    return HAL_OK;
}

/*
 * 设置回响等待超时（单位 us），用于初判上升沿与测量高电平宽度。
 * handle：驱动句柄；timeout_us：超时，最小 100us。
 * 返回 HAL_OK；句柄无效/未初始化或超时过小 HAL_INVALID_PARAM。
 */
int hc_sr04_set_timeout(hc_sr04_handle_t *handle, uint32_t timeout_us)
{
    int ret = hc_sr04_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (timeout_us < 100U) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->timeout_us = timeout_us;
    return HAL_OK;
}

/*
 * 测量一次回响高电平宽度（单位 us）。
 * 流程：检查 ECHO 是否仍为高（是则返回忙）→ TRIG 低 2us + 高 10us 触发 →
 * 等待上升沿 → 测量高电平持续时间。等待期间按 1us 步进忙等。
 * handle：驱动句柄；echo_us：输出高电平宽度。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；回响未结束 HAL_BUSY；
 * 无上升沿或回声卡高 HAL_TIMEOUT；GPIO 读失败 HAL_IO_ERROR。
 */
int hc_sr04_read_us(hc_sr04_handle_t *handle, uint32_t *echo_us)
{
    uint32_t high_us = 0U;
    int ret;

    if (echo_us == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = hc_sr04_check(handle);
    if (ret != HAL_OK) {
        return ret;
    }

    /* 上一次回响未结束，直接返回忙 */
    ret = hal_gpio_read_level(handle->echo);
    if (ret < 0) {
        return (int)HAL_IO_ERROR;
    }
    if (ret != 0) {
        return (int)HAL_BUSY;
    }

    /* 触发脉冲：低 2us + 高 10us（datasheet 要求 >=10us 高电平） */
    if (hal_gpio_write(handle->trig, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    hal_delay_us(2);
    if (hal_gpio_write(handle->trig, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    hal_delay_us(10);
    if (hal_gpio_write(handle->trig, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 等待回响上升沿 */
    ret = hc_sr04_wait_level(handle, 1, handle->timeout_us, NULL);
    if (ret != HAL_OK) {
        LOG_DEBUG(HC_SR04_TAG, "no rising edge");
        return ret;
    }

    /* 测量高电平持续时间 */
    ret = hc_sr04_wait_level(handle, 0, handle->timeout_us, &high_us);
    if (ret != HAL_OK) {
        LOG_WARN(HC_SR04_TAG, "echo stuck high");
        return ret;
    }

    *echo_us = high_us;
    return HAL_OK;
}

/*
 * 测量距离（单位 cm）：distance = echo_us / 58（声速往返换算）。
 * 超过 HC_SR04_MAX_RANGE_CM 视为超量程并返回 HAL_OVERFLOW。
 * handle：驱动句柄；distance_cm：输出距离。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；其它错误透传自 hc_sr04_read_us()。
 */
int hc_sr04_read(hc_sr04_handle_t *handle, float *distance_cm)
{
    uint32_t echo_us = 0U;
    int ret;

    if (distance_cm == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = hc_sr04_read_us(handle, &echo_us);
    if (ret != HAL_OK) {
        return ret;
    }

    *distance_cm = (float)echo_us / HC_SR04_US_PER_CM;
    if (*distance_cm > HC_SR04_MAX_RANGE_CM) {
        return (int)HAL_OVERFLOW;
    }
    return HAL_OK;
}

/*
 * 多次测量取平均（丢弃失败样本），相邻两次测量间隔 60ms 以等待回响余波消散。
 * handle：驱动句柄；samples：采样次数 1~HC_SR04_AVG_MAX_SAMPLES；distance_cm：输出均值。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；全部样本失败 HAL_TIMEOUT。
 */
int hc_sr04_read_average(hc_sr04_handle_t *handle, uint8_t samples, float *distance_cm)
{
    float sum = 0.0f;
    uint8_t valid = 0U;
    uint8_t i;
    int ret;

    if (distance_cm == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = hc_sr04_check(handle);
    if (ret != HAL_OK) {
        return ret;
    }
    if (samples == 0U || samples > HC_SR04_AVG_MAX_SAMPLES) {
        return (int)HAL_INVALID_PARAM;
    }

    for (i = 0U; i < samples; i++) {
        float value = 0.0f;

        if (hc_sr04_read(handle, &value) == HAL_OK) {
            sum += value;
            valid++;
        }
        /* 相邻测量的回响余波需要间隔（datasheet 建议 >60ms） */
        ros_sleep_ms(60U);
    }

    if (valid == 0U) {
        return (int)HAL_TIMEOUT;
    }
    *distance_cm = sum / (float)valid;
    return HAL_OK;
}
