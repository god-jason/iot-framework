#include "mq2.h"
#include "mq2_register.h"
#include "ros.h"
#include "common.h"

/* 电压 -> Rs：Rs = RL * (Vc - Vout) / Vout */
/* 由分压电压换算传感器电阻：Rs = RL * (Vc - Vout) / Vout。
 * adc_mv 无效（0 或 >= Vc）时返回 0，调用方需判 0。
 */
static float mq2_rs_from_mv(uint16_t adc_mv, uint16_t vc_mv, uint16_t rl_ohm)
{
    if (adc_mv == 0U || adc_mv >= vc_mv) {
        return 0.0f;
    }
    return (float)rl_ohm * ((float)vc_mv - (float)adc_mv) / (float)adc_mv;
}

/* 校验句柄非空且已完成初始化，返回 HAL_OK 或 HAL_INVALID_PARAM。 */
static int mq2_check(const mq2_handle_t *handle)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 初始化 MQ2（可燃气体/烟雾）驱动，仅保存标定参数，不访问硬件。
 * vc_mv 为加热/分压供电电压（0 用默认值）；rl_ohm 为负载电阻（0 用默认值）。
 * 初始未标定：r0_ohm=0，此时 read 只输出电压与 Rs。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq2_init(mq2_handle_t *handle, uint16_t vc_mv, uint16_t rl_ohm)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->vc_mv = (vc_mv != 0U) ? vc_mv : MQ2_DEFAULT_VC_MV;
    handle->rl_ohm = (rl_ohm != 0U) ? rl_ohm : MQ2_DEFAULT_RL_OHM;
    handle->r0_ohm = 0U;
    handle->ppm_scale = 0.0f;
    handle->initialized = true;

    LOG_INFO("mq2", "init ok, vc=%umV rl=%uohm",
          (unsigned)handle->vc_mv, (unsigned)handle->rl_ohm);
    return HAL_OK;
}

/* 反初始化：清除标定参数与初始化标志。 */
int mq2_deinit(mq2_handle_t *handle)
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
 * adc_mv 需在 [MQ2_MIN_VALID_MV, vc_mv) 内，clean_air_ratio 需大于 0。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq2_calibrate_r0(mq2_handle_t *handle, uint16_t adc_mv, float clean_air_ratio)
{
    float rs;
    int ret = mq2_check(handle);

    if (ret != HAL_OK) {
        return ret;
    }
    if (clean_air_ratio <= 0.0f || adc_mv < MQ2_MIN_VALID_MV || adc_mv >= handle->vc_mv) {
        return (int)HAL_INVALID_PARAM;
    }

    rs = mq2_rs_from_mv(adc_mv, handle->vc_mv, handle->rl_ohm);
    if (rs <= 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }
    /* 洁净空气中的 Rs/R0 已知，则 R0 = Rs_clean / ratio */
    handle->r0_ohm = (uint32_t)(rs / clean_air_ratio + 0.5f);
    if (handle->r0_ohm == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    LOG_INFO("mq2", "R0 calibrated: %luohm", (unsigned long)handle->r0_ohm);
    return HAL_OK;
}

/* 设置线性浓度换算系数（ppm = ppm_scale * Rs/R0），负值视为非法。 */
int mq2_set_ppm_scale(mq2_handle_t *handle, float ppm_scale)
{
    int ret = mq2_check(handle);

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
 * adc_mv 需在 [MQ2_MIN_VALID_MV, vc_mv) 内，否则返回 HAL_INVALID_PARAM。
 * 未标定 R0 或未设置 ppm_scale 时，对应字段保持 0 且 ppm_valid=false。
 * 返回 HAL_INVALID_PARAM/HAL_OK。
 */
int mq2_read(mq2_handle_t *handle, uint16_t adc_mv, mq2_data_t *data)
{
    int ret = mq2_check(handle);

    if (ret != HAL_OK || data == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    data->mv = adc_mv;
    data->rs_ohm = 0.0f;
    data->ratio = 0.0f;
    data->ppm_est = 0.0f;
    data->ppm_valid = false;

    if (adc_mv < MQ2_MIN_VALID_MV || adc_mv >= handle->vc_mv) {
        LOG_WARN("mq2", "adc %umV out of range", (unsigned)adc_mv);
        return (int)HAL_INVALID_PARAM;
    }

    data->rs_ohm = mq2_rs_from_mv(adc_mv, handle->vc_mv, handle->rl_ohm);
    if (handle->r0_ohm == 0U) {
        /* 未标定 R0：只输出原始电压与 Rs，不编造浓度 */
        return HAL_OK;
    }

    data->ratio = data->rs_ohm / (float)handle->r0_ohm;
    if (handle->ppm_scale > 0.0f) {
        /* 线性近似，真实关系为 ppm = A*(Rs/R0)^B，需按 datasheet 标定 */
        data->ppm_est = handle->ppm_scale * data->ratio;
        data->ppm_valid = true;
    }
    return HAL_OK;
}
