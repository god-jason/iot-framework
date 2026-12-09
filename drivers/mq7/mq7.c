#include "mq7.h"
#include "mq7_register.h"
#include "ros.h"
#include "common.h"

/* Rs = RL * (Vc - Vout) / Vout */
/* 由分压电压换算传感器电阻：Rs = RL * (Vc - Vout) / Vout。
 * adc_mv 无效（0 或 >= Vc）时返回 0，调用方需判 0。
 */
static float mq7_rs_from_mv(uint16_t adc_mv, uint16_t vc_mv, uint16_t rl_ohm)
{
    if (adc_mv == 0U || adc_mv >= vc_mv) {
        return 0.0f;
    }
    return (float)rl_ohm * ((float)vc_mv - (float)adc_mv) / (float)adc_mv;
}

/* 校验句柄非空且已完成初始化，返回 HAL_OK 或 HAL_INVALID_PARAM。 */
static int mq7_check(const mq7_handle_t *handle)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 初始化 MQ7（一氧化碳）驱动，仅保存标定参数，不访问硬件。
 * vc_mv 为供电电压（0 用默认值）；rl_ohm 为负载电阻（0 用默认值）。
 * 初始未标定：r0_ohm=0，此时 read 只输出电压与 Rs。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq7_init(mq7_handle_t *handle, uint16_t vc_mv, uint16_t rl_ohm)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->vc_mv = (vc_mv != 0U) ? vc_mv : MQ7_DEFAULT_VC_MV;
    handle->rl_ohm = (rl_ohm != 0U) ? rl_ohm : MQ7_DEFAULT_RL_OHM;
    handle->r0_ohm = 0U;
    handle->ppm_scale = 0.0f;
    handle->initialized = true;
    LOG_INFO("mq7", "init ok, vc=%umV rl=%uohm",
          (unsigned)handle->vc_mv, (unsigned)handle->rl_ohm);
    return HAL_OK;
}

/* 反初始化：清除标定参数与初始化标志。 */
int mq7_deinit(mq7_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->r0_ohm = 0U;
    handle->ppm_scale = 0.0f;
    return HAL_OK;
}

/* 用洁净空气下的 ADC 电压标定 R0：R0 = Rs_clean / clean_air_ratio。
 * adc_mv 需在 [MQ7_MIN_VALID_MV, vc_mv) 内，clean_air_ratio 需大于 0。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq7_calibrate_r0(mq7_handle_t *handle, uint16_t adc_mv, float clean_air_ratio)
{
    float rs;
    int ret = mq7_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (clean_air_ratio <= 0.0f || adc_mv < MQ7_MIN_VALID_MV || adc_mv >= handle->vc_mv) {
        return (int)HAL_INVALID_PARAM;
    }
    rs = mq7_rs_from_mv(adc_mv, handle->vc_mv, handle->rl_ohm);
    if (rs <= 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->r0_ohm = (uint32_t)(rs / clean_air_ratio + 0.5f);
    if (handle->r0_ohm == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    LOG_INFO("mq7", "R0 calibrated: %luohm", (unsigned long)handle->r0_ohm);
    return HAL_OK;
}

/* 设置线性浓度换算系数（ppm = ppm_scale * Rs/R0），负值视为非法。 */
int mq7_set_ppm_scale(mq7_handle_t *handle, float ppm_scale)
{
    int ret = mq7_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (ppm_scale < 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->ppm_scale = ppm_scale;
    return HAL_OK;
}

/* 用一次 ADC 采样值计算 Rs、Rs/R0 与估算浓度。
 * adc_mv 需在 [MQ7_MIN_VALID_MV, vc_mv) 内，否则返回 HAL_INVALID_PARAM。
 * 未标定 R0 或未设置 ppm_scale 时，对应字段保持 0 且 ppm_valid=false。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq7_read(mq7_handle_t *handle, uint16_t adc_mv, mq7_data_t *data)
{
    int ret = mq7_check(handle);

    if (ret != HAL_OK || data == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    data->mv = adc_mv;
    data->rs_ohm = 0.0f;
    data->ratio = 0.0f;
    data->ppm_est = 0.0f;
    data->ppm_valid = false;

    if (adc_mv < MQ7_MIN_VALID_MV || adc_mv >= handle->vc_mv) {
        LOG_WARN("mq7", "adc %umV out of range", (unsigned)adc_mv);
        return (int)HAL_INVALID_PARAM;
    }
    data->rs_ohm = mq7_rs_from_mv(adc_mv, handle->vc_mv, handle->rl_ohm);
    if (handle->r0_ohm == 0U) {
        return HAL_OK;   /* 未标定 R0：只输出 mv 与 Rs */
    }
    data->ratio = data->rs_ohm / (float)handle->r0_ohm;
    if (handle->ppm_scale > 0.0f) {
        data->ppm_est = handle->ppm_scale * data->ratio;   /* 线性近似，需标定 */
        data->ppm_valid = true;
    }
    return HAL_OK;
}
