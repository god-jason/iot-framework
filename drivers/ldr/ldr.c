#include "ldr.h"
#include "ldr_register.h"
#include "ros.h"
#include "common.h"

/*
 * 校验 LDR 句柄是否可用。
 * handle：驱动句柄，要求已绑定 ADC 实例。
 * 返回 HAL_OK；句柄/ADC 为空 HAL_INVALID_PARAM；未初始化 HAL_NOT_READY。
 */
static int ldr_check(const ldr_handle_t *handle)
{
    if (handle == NULL || handle->adc == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (!handle->initialized) {
        return (int)HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * 初始化 LDR 光敏电阻采样：配置 ADC 通道（rank=1，采样时间由平台默认），
 * 并载入默认基准电压、暗/亮校准电压。
 * handle：驱动句柄；adc：已初始化的 ADC 实例；channel：ADC 通道号。
 * 返回 HAL_OK；参数为空 HAL_INVALID_PARAM；通道配置失败 HAL_IO_ERROR。
 * 前置条件：adc 已完成 HAL 层初始化。
 */
int ldr_init(ldr_handle_t *handle, hal_adc_t *adc, uint8_t channel)
{
    hal_adc_channel_config_t cfg;
    uint32_t adc_max;

    if (handle == NULL || adc == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    cfg.channel = channel;
    cfg.rank = 1U;
    cfg.sample_time = 0U;   /* 0：由平台选择默认采样时间 */
    if (hal_adc_config_channel(adc, &cfg) != HAL_OK) {
        LOG_ERROR("ldr", "adc channel %u config failed", (unsigned)channel);
        return (int)HAL_IO_ERROR;
    }

    adc_max = hal_adc_get_max_value(adc);

    handle->adc = adc;
    handle->channel = channel;
    handle->vref_mv = LDR_DEFAULT_VREF_MV;
    handle->adc_max = (adc_max != 0U) ? adc_max : LDR_DEFAULT_ADC_MAX;
    handle->dark_mv = LDR_DEFAULT_DARK_MV;
    handle->bright_mv = LDR_DEFAULT_BRIGHT_MV;
    handle->initialized = true;

    LOG_INFO("ldr", "init ok, ch=%u, dark=%.0fmV, bright=%.0fmV",
          (unsigned)channel, (float)handle->dark_mv, (float)handle->bright_mv);
    return HAL_OK;
}

/*
 * 反初始化 LDR：解除 ADC 绑定并清除初始化标志。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM。
 */
int ldr_deinit(ldr_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->adc = NULL;
    handle->initialized = false;
    return HAL_OK;
}

/*
 * 读取一次 ADC 原始码值，单次读取超时为 LDR_ADC_TIMEOUT_MS。
 * handle：驱动句柄；raw：输出原始值。
 * 返回 HAL_OK；句柄无效/未初始化返回对应错误码；raw 为空 HAL_INVALID_PARAM；
 * ADC 读取失败 HAL_IO_ERROR。
 */
int ldr_read_raw(ldr_handle_t *handle, uint32_t *raw)
{
    int ret = ldr_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (raw == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (hal_adc_read(handle->adc, handle->channel, raw, LDR_ADC_TIMEOUT_MS) != HAL_OK) {
        LOG_ERROR("ldr", "adc read failed");
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/*
 * 读取并换算光照百分比（0~100）。
 * 换算：mv = raw * vref_mv / adc_max；percent = (mv - dark_mv) * 100 / (bright_mv - dark_mv)，
 * 超出校准区间的结果会被限幅到 0~100 并告警。
 * handle：驱动句柄；data：输出结构体（原始值与百分比）。
 * 返回 HAL_OK；data 为空 HAL_INVALID_PARAM；校准区间无效 HAL_HW_ERROR；
 * 其余错误透传自 ldr_read_raw()。
 */
int ldr_read(ldr_handle_t *handle, ldr_data_t *data)
{
    float mv;
    float span;
    float value;
    int ret;

    if (data == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    data->raw = 0U;
    data->percent = 0.0f;

    ret = ldr_read_raw(handle, &data->raw);
    if (ret != HAL_OK) {
        return ret;
    }

    span = handle->bright_mv - handle->dark_mv;
    if (span == 0.0f) {
        LOG_ERROR("ldr", "invalid calibration span");
        return (int)HAL_HW_ERROR;
    }

    mv = (float)data->raw * handle->vref_mv / (float)handle->adc_max;
    value = (mv - handle->dark_mv) * 100.0f / span;
    if (value < 0.0f || value > 100.0f) {
        LOG_WARN("ldr", "mv=%.0f out of calibrated span", (float)mv);
    }

    if (value < 0.0f) {
        value = 0.0f;
    } else if (value > 100.0f) {
        value = 100.0f;
    }
    data->percent = value;
    return HAL_OK;
}

/*
 * 设置暗/亮两点校准电压（mV），两者跨度不能小于 LDR_MIN_SPAN_MV。
 * handle：驱动句柄；dark_mv：遮光时电压；bright_mv：强光时电压。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int ldr_set_calibration(ldr_handle_t *handle, float dark_mv, float bright_mv)
{
    float span;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    span = bright_mv - dark_mv;
    if (span < 0.0f) {
        span = -span;
    }
    if (span < LDR_MIN_SPAN_MV) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->dark_mv = dark_mv;
    handle->bright_mv = bright_mv;
    return HAL_OK;
}

/*
 * 设置 ADC 参考电压与满量程码值，用于 mV 换算。
 * handle：驱动句柄；vref_mv：参考电压（必须 > 0）；adc_max：满量程码值（必须 > 0）。
 * 返回 HAL_OK 或 HAL_INVALID_PARAM。不要求句柄已初始化。
 */
int ldr_set_reference(ldr_handle_t *handle, float vref_mv, uint32_t adc_max)
{
    if (handle == NULL || vref_mv <= 0.0f || adc_max == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->vref_mv = vref_mv;
    handle->adc_max = adc_max;
    return HAL_OK;
}
