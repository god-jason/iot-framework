#include "acs712.h"
#include "acs712_register.h"
#include "ros.h"
#include "common.h"

/*
 * 校验 ACS712 句柄是否可用于读写。
 * handle：驱动句柄，要求已绑定 ADC 实例。
 * 返回 HAL_OK；句柄/ADC 为空返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 */
static int acs712_check(const acs712_handle_t *handle)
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
 * 初始化 ACS712 电流传感器。
 * 配置指定 ADC 通道（rank=1，采样时间交由平台默认值），并载入默认基准电压、
 * 灵敏度与零点；ACS712 为霍尔式传感器，静态输出约为 VCC/2（默认 2500mV）。
 * handle：驱动句柄；adc：已初始化的 ADC 实例；channel：ADC 通道号。
 * 返回 HAL_OK；参数为空 HAL_INVALID_PARAM；通道配置失败 HAL_IO_ERROR。
 * 前置条件：adc 已完成 HAL 层初始化，且通道号在平台支持范围内。
 */
int acs712_init(acs712_handle_t *handle, hal_adc_t *adc, uint8_t channel)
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
        LOG_ERROR("acs712", "adc channel %u config failed", (unsigned)channel);
        return (int)HAL_IO_ERROR;
    }

    adc_max = hal_adc_get_max_value(adc);

    handle->adc = adc;
    handle->channel = channel;
    handle->vref_mv = ACS712_DEFAULT_VREF_MV;
    handle->adc_max = (adc_max != 0U) ? adc_max : ACS712_DEFAULT_ADC_MAX;
    handle->sens_mv_per_a = ACS712_DEFAULT_SENS_MV_PER_A;
    handle->zero_mv = ACS712_DEFAULT_ZERO_MV;
    handle->initialized = true;

    LOG_INFO("acs712", "init ok, ch=%u, sens=%.0fmV/A, zero=%.0fmV",
          (unsigned)channel, (float)handle->sens_mv_per_a, (float)handle->zero_mv);
    return HAL_OK;
}

/*
 * 反初始化 ACS712：解除 ADC 绑定并清除初始化标志。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int acs712_deinit(acs712_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->adc = NULL;
    handle->initialized = false;
    return HAL_OK;
}

/*
 * 读取一次 ADC 原始码值，单次读取超时为 ACS712_ADC_TIMEOUT_MS。
 * handle：驱动句柄；raw：输出原始采样值。
 * 返回 HAL_OK；句柄无效/未初始化返回对应错误码；raw 为空 HAL_INVALID_PARAM；
 * ADC 读取失败 HAL_IO_ERROR。
 */
int acs712_read_raw(acs712_handle_t *handle, uint32_t *raw)
{
    int ret = acs712_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (raw == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (hal_adc_read(handle->adc, handle->channel, raw, ACS712_ADC_TIMEOUT_MS) != HAL_OK) {
        LOG_ERROR("acs712", "adc read failed");
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/*
 * 读取并换算电流值（单位 A）。
 * 换算公式：mv = raw * vref_mv / adc_max，current = (mv - zero_mv) / sens_mv_per_a。
 * 原始值贴地/贴顶时给出饱和告警；超出 ±ACS712_CURRENT_LIMIT_A 时按量程限幅。
 * handle：驱动句柄；amps：输出电流（A，带符号）。
 * 返回 HAL_OK；amps 为空 HAL_INVALID_PARAM，其余错误透传自 acs712_read_raw()。
 */
int acs712_read(acs712_handle_t *handle, float *amps)
{
    uint32_t raw = 0U;
    float mv;
    float current;
    int ret;

    if (amps == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = acs712_read_raw(handle, &raw);
    if (ret != HAL_OK) {
        return ret;
    }
    if (raw == 0U || raw >= handle->adc_max) {
        /* 输出贴地或贴顶：常见于超量程、未接线、ADC 基准不匹配 */
        LOG_WARN("acs712", "adc saturated (raw=%lu)", (unsigned long)raw);
    }

    mv = (float)raw * handle->vref_mv / (float)handle->adc_max;
    current = (mv - handle->zero_mv) / handle->sens_mv_per_a;

    if (current > ACS712_CURRENT_LIMIT_A || current < -ACS712_CURRENT_LIMIT_A) {
        LOG_WARN("acs712", "current %.1fA out of range, check vref/divider", (float)current);
        current = (current > 0.0f) ? ACS712_CURRENT_LIMIT_A
                                   : -ACS712_CURRENT_LIMIT_A;
    }

    *amps = current;
    return HAL_OK;
}

/*
 * 设置电流校准参数：灵敏度（mV/A）与零电流输出（mV）。
 * 用于消除器件个体偏差及零点漂移；灵敏度必须为正、零点必须非负。
 * handle：驱动句柄；sens_mv_per_a：灵敏度；zero_mv：零点电压。
 * 返回 HAL_OK 或 HAL_INVALID_PARAM。
 */
int acs712_set_calibration(acs712_handle_t *handle, float sens_mv_per_a, float zero_mv)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (sens_mv_per_a <= 0.0f || zero_mv < 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->sens_mv_per_a = sens_mv_per_a;
    handle->zero_mv = zero_mv;
    return HAL_OK;
}

/*
 * 设置 ADC 参考电压与满量程码值，用于 mV 换算。
 * handle：驱动句柄；vref_mv：参考电压（mV，必须 > 0）；adc_max：满量程码值（必须 > 0）。
 * 返回 HAL_OK 或 HAL_INVALID_PARAM。不要求句柄已初始化。
 */
int acs712_set_reference(acs712_handle_t *handle, float vref_mv, uint32_t adc_max)
{
    if (handle == NULL || vref_mv <= 0.0f || adc_max == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->vref_mv = vref_mv;
    handle->adc_max = adc_max;
    return HAL_OK;
}
