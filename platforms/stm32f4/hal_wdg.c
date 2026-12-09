/*
 * hal_wdg.c - STM32F4 WDG HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/*
 * 把分频系数映射为 IWDG_PRESCALER_x。
 * 说明：IWDG 由独立 LSI（约 32kHz，个体差异大）驱动，分频只支持 4/8/.../256；
 *       非法值按最小分频 4 处理（超时最短，偏安全）。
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

/*
 * 把分频系数映射为 WWDG_PRESCALER_x。
 * 说明：WWDG 由 PCLK1 驱动，分频只支持 1/2/4/8；
 *       分频越小计数越快，相同计数器值对应的超时越短。
 */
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
 * 初始化独立看门狗或窗口看门狗，并按超时时间反算计数器。
 * 参数：type 选择 IWDG/WWDG；timeout_ms 为目标超时；
 *       window_ms 仅对 WWDG 有效，为允许喂狗的窗口下限（0 表示不限制）。
 * 返回：HAL_OK；已初始化返回 HAL_ALREADY_INIT；句柄无效返回
 *       HAL_NOT_READY；Cube 初始化失败返回 HAL_ERROR。
 * 硬件：IWDG 时钟按 LSI≈40kHz 估算（取偏大的典型值以覆盖个体差异），
 *       超时 = 4*2^presc*(reload+1)/LSI，reload 为 12 位（0..4095）；
 *       init 时即启动，之后无法关闭（只能复位停止）。
 *       WWDG 计数 = PCLK1/(4096*2^presc) 递减，计数器高 6 位有效（0x40..0x7F），
 *       窗口必须 >= 0x40 且不超过计数器初值；超时会先触发 EWI（此处关闭）。
 * 注意：WWDG 的 window_ms 换算依赖 PCLK1，时钟变更后需重新 init。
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

/*
 * 启动看门狗（占位）。
 * 返回：未初始化返回 HAL_NOT_READY，否则恒返回 HAL_OK。
 * 说明：IWDG 在 HAL_IWDG_Init() 写 KR 后已自动运行，WWDG 也在 Init 中使能，
 *       不存在独立的“启动”步骤，故这里只做状态检查。
 */
int hal_wdg_start(hal_wdg_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    /* IWDG/WWDG 在 HAL_xxx_Init() 时已启动。 */
    return HAL_OK;
}

/*
 * 喂狗（重装计数器）。
 * 返回：Cube 状态映射后的结果；未初始化/句柄为空返回 HAL_NOT_READY。
 * 约束：IWDG 写入 0xAAAA 到 KR；WWDG 写 CR 的 T6 位。
 *       WWDG 必须在计数器 <= 窗口值之后喂狗，过早喂狗会立即触发复位，
 *       窗口模式下的喂狗时机需由任务周期严格保证。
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

/*
 * 停止看门狗（占位）。
 * 返回：恒为 HAL_NOT_SUPPORTED。
 * 说明：IWDG 一旦启动就无法软件关闭；WWDG 也只能靠复位或时钟停止失效，
 *       这是硬件设计上的安全特性，避免程序错误地关掉看门狗。
 */
int hal_wdg_stop(hal_wdg_t *handle)
{
    HAL_UNUSED(handle);
    /* IWDG 启动后无法停止；WWDG 只能通过复位关闭。 */
    return HAL_NOT_SUPPORTED;
}

/*
 * 判断本次复位是否由看门狗触发。
 * 返回：IWDG 或 WWDG 复位标志任一置位时为 true。
 * 说明：标志位于 RCC_CSR，需在启动早期读取；hal_wdg_clear_reset_flag
 *       或任何复位标志清除操作都会让其失效。
 */
bool hal_wdg_is_reset(void)
{
    return (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST) != RESET) ||
           (__HAL_RCC_GET_FLAG(RCC_FLAG_WWDGRST) != RESET);
}

/*
 * 清除 RCC_CSR 中的全部复位标志（含看门狗标志）。
 * 返回：无。
 * 注意：该宏会一次性清掉引脚/上电/软件等所有复位源标志，
 *       若还需区分其它复位原因，必须先读走再清。
 */
void hal_wdg_clear_reset_flag(void)
{
    __HAL_RCC_CLEAR_RESET_FLAGS();
}


#endif /* ROS_STM32_F4 */
