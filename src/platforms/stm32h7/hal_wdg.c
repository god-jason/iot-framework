/*
 * hal_wdg.c - STM32H7 WDG HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/*
 * IWDG 分频值映射为 IWDG_PRESCALER_x。
 * 说明：只支持 4/8/16/32/64/128/256，其它值按 4 处理；分频越大，
 *       同一重装值对应的超时越长。
 */
static uint32_t stm32_iwdg_prescaler(uint32_t divider)
{
    switch (divider) {
    case 8U:
        return IWDG_PRESCALER_8;
    case 16U:
        return IWDG_PRESCALER_16;
    case 32U:
        return IWDG_PRESCALER_32;
    case 64U:
        return IWDG_PRESCALER_64;
    case 128U:
        return IWDG_PRESCALER_128;
    case 256U:
        return IWDG_PRESCALER_256;
    case 4U:
    default:
        return IWDG_PRESCALER_4;
    }
}

/* WWDG 分频值映射为 WWDG_PRESCALER_x；只支持 1/2/4/8，其它值按 1 处理。 */
static uint32_t stm32_wwdg_prescaler(uint32_t divider)
{
    switch (divider) {
    case 2U:
        return WWDG_PRESCALER_2;
    case 4U:
        return WWDG_PRESCALER_4;
    case 8U:
        return WWDG_PRESCALER_8;
    case 1U:
    default:
        return WWDG_PRESCALER_1;
    }
}

/*
 * 初始化独立看门狗（IWDG）或窗口看门狗（WWDG）。
 * 参数：config - type 选择看门狗；timeout_ms 超时；window_ms 仅 WWDG 使用
 *       （0 表示不设窗口限制）。
 * 返回：HAL_OK；参数/句柄非法、已初始化或 Cube 失败返回对应错误码。
 * 前提：handle->base.instance 指向已初始化的 IWDG/WWDG 句柄；IWDG 时钟为
 *       LSI（约 40kHz），WWDG 时钟取 PCLK1。
 * 说明：IWDG 由 timeout_ms 反算分频与重装值（超时受 4095 上限截断）；
 *       WWDG 计数器只有 7 位，且必须在计数器落入窗口前喂狗，否则同样复位。
 * 注意：两者在 HAL_xxx_Init() 时即启动，之后无法关闭。
 */
int hal_wdg_init(hal_wdg_t *handle,
                            const hal_wdg_config_t *config)
{
    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    if (config->type == HAL_WDG_INDEPENDENT) {
        IWDG_HandleTypeDef *hiwdg =
            (IWDG_HandleTypeDef *)handle->base.instance;
        uint64_t ticks;
        uint32_t divider = 4U;
        uint32_t reload;

        if (hiwdg == NULL) {
            return HAL_NOT_READY;
        }
        if (hiwdg->Instance == NULL) {
            hiwdg->Instance = IWDG;
        }

        /* LSI 约 40kHz。 */
        ticks = (uint64_t)config->timeout_ms * 40U;
        while ((divider < 256U) && ((ticks / divider) > 4095U)) {
            divider <<= 1;
        }
        reload = (uint32_t)(ticks / divider);
        if (reload == 0U) {
            reload = 1U;
        }
        if (reload > 4095U) {
            reload = 4095U;
        }

        memset(&hiwdg->Init, 0, sizeof(hiwdg->Init));
        hiwdg->Init.Prescaler = stm32_iwdg_prescaler(divider);
        hiwdg->Init.Reload = reload;

        if (HAL_IWDG_Init(hiwdg) != HAL_OK) {
            handle->base.state = HAL_STATE_ERROR;
            return HAL_ERROR;
        }
    } else {
        WWDG_HandleTypeDef *hwwdg =
            (WWDG_HandleTypeDef *)handle->base.instance;
        uint64_t pclk_ticks;
        uint64_t unit;
        uint32_t divider = 1U;
        uint32_t counter_ticks;
        uint32_t pclk;

        if ((hwwdg == NULL) || (hwwdg->Instance != WWDG)) {
            return HAL_NOT_READY;
        }

        pclk = HAL_RCC_GetPCLK1Freq();
        pclk_ticks = ((uint64_t)config->timeout_ms * pclk) / 1000U;
        while ((divider < 8U) &&
               ((pclk_ticks / divider) > (4096ULL * 64ULL))) {
            divider <<= 1;
        }

        unit = 4096ULL * divider;
        counter_ticks = (uint32_t)(pclk_ticks / unit);
        if (counter_ticks == 0U) {
            counter_ticks = 1U;
        }
        if (counter_ticks > 64U) {
            counter_ticks = 64U;
        }

        memset(&hwwdg->Init, 0, sizeof(hwwdg->Init));
        hwwdg->Init.Prescaler = stm32_wwdg_prescaler(divider);
        hwwdg->Init.Counter = (uint32_t)(0x3FU + counter_ticks);
        hwwdg->Init.EWIMode = WWDG_EWI_DISABLE;

        if (config->window_ms == 0U) {
            hwwdg->Init.Window = 0x7FU;
        } else {
            uint32_t window_ticks = (uint32_t)((((uint64_t)config->window_ms *
                                                 pclk) / 1000U) / unit);
            uint32_t window = 0x3FU + window_ticks;
            if (window > hwwdg->Init.Counter) {
                window = hwwdg->Init.Counter;
            }
            if (window < 0x40U) {
                window = 0x40U;
            }
            hwwdg->Init.Window = window;
        }

        if (HAL_WWDG_Init(hwwdg) != HAL_OK) {
            handle->base.state = HAL_STATE_ERROR;
            return HAL_ERROR;
        }
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 看门狗已在初始化时启动，本函数只校验句柄。返回 HAL_OK / HAL_NOT_READY。 */
int hal_wdg_start(hal_wdg_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    /* IWDG/WWDG 在 HAL_xxx_Init() 时已启动。 */
    return HAL_OK;
}

/*
 * 喂狗：IWDG 写重装键，WWDG 写计数器。
 * 返回：HAL_OK；未初始化 HAL_NOT_READY；Cube 状态经 ros_cube_status() 转换。
 * 注意：WWDG 在窗口外喂狗会立即触发复位，喂狗周期必须落在窗口内。
 */
int hal_wdg_refresh(hal_wdg_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }

    if (handle->config.type == HAL_WDG_INDEPENDENT) {
        IWDG_HandleTypeDef *hiwdg =
            (IWDG_HandleTypeDef *)handle->base.instance;
        if (hiwdg == NULL) {
            return HAL_NOT_READY;
        }
        return ros_cube_status(HAL_IWDG_Refresh(hiwdg));
    } else {
        WWDG_HandleTypeDef *hwwdg =
            (WWDG_HandleTypeDef *)handle->base.instance;
        if (hwwdg == NULL) {
            return HAL_NOT_READY;
        }
        return ros_cube_status(HAL_WWDG_Refresh(hwwdg));
    }
}

/* 看门狗启动后无法停止（IWDG 只能复位，WWDG 只能靠复位关闭）。恒返回 HAL_NOT_SUPPORTED。 */
int hal_wdg_stop(hal_wdg_t *handle)
{
    HAL_UNUSED(handle);
    /* IWDG 启动后无法停止；WWDG 只能通过复位关闭。 */
    return HAL_NOT_SUPPORTED;
}

/* 查询本次复位是否由 IWDG/WWDG 触发（读 RCC 复位标志，不自动清除）。 */
bool hal_wdg_is_reset(void)
{
    return (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST) != RESET) ||
           (__HAL_RCC_GET_FLAG(RCC_FLAG_WWDGRST) != RESET);
}

/* 清除全部 RCC 复位标志；建议在启动早期调用一次，避免后续误判复位原因。 */
void hal_wdg_clear_reset_flag(void)
{
    __HAL_RCC_CLEAR_RESET_FLAGS();
}


#endif /* ROS_STM32_H7 */
