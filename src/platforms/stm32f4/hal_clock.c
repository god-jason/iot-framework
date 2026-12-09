/*
 * hal_clock.c - STM32F4 CLOCK HAL 适配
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
 * 为 APB 总线挑选不超上限的分频系数。
 * 参数：hclk 为 AHB 时钟，max_clock 为该 APB 的上限（F4 为 APB1 42MHz、APB2 84MHz）。
 * 返回：RCC_HCLK_DIVx 宏值（1/2/4/8/16）。
 * 说明：硬件只支持 2 的幂次分频，因此取使 hclk/divider <= max_clock 的最小分频；
 *       分频仍不足时（divider 到 16）返回最大分频，由调用方保证 hclk 不超规格。
 */
static uint32_t stm32_apb_divider(uint32_t hclk, uint32_t max_clock)
{
    uint32_t divider = 1U;

    while (((hclk / divider) > max_clock) && (divider < 16U)) {
        divider <<= 1;
    }

    switch (divider) {
    case 2U:
        return RCC_HCLK_DIV2;
    case 4U:
        return RCC_HCLK_DIV4;
    case 8U:
        return RCC_HCLK_DIV8;
    case 16U:
        return RCC_HCLK_DIV16;
    case 1U:
    default:
        return RCC_HCLK_DIV1;
    }
}

/*
 * 配置系统时钟源（HSI/HSE/PLL/LSI/LSE）与总线分频。
 * 参数：source 选择时钟源；PLL 时 pll_frequency 优先，其次 frequency，
 *       都为 0 时默认 168MHz；其他源忽略这两个字段。
 * 返回：HAL_OK；config 为空返回 HAL_INVALID_PARAM；PLL 但 HSE_VALUE 为 0
 *       返回 HAL_NOT_SUPPORTED；Cube 配置失败返回 HAL_ERROR。
 * 时序：PLL 路径固定 VCO 输入 1MHz（PLLM = HSE/1MHz，限制 2..63），
 *       PLLP 固定 2 分频，PLLQ 固定 7（得到 48MHz 供 USB/SDIO/RNG）；
 *       PLLN = 目标频率*2/1MHz（限制 50..432），即 VCO = 目标*2。
 * 约束：FLASH 等待周期按 3.3V 供电每 30MHz 一个 WS 计算，最高 15WS；
 *       全程按 AHB=SYSCLK（不分频）配置，APB1/APB2 自动分频；
 *       LSI/LSE 分支只开振荡器，不切换系统时钟、也不调 HAL_RCC_ClockConfig。
 */
int hal_clock_init(const hal_clock_config_t *config)
{
    RCC_OscInitTypeDef oscillator;
    RCC_ClkInitTypeDef clock;
    uint32_t target;
    uint32_t source;
    uint32_t latency;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }

    memset(&oscillator, 0, sizeof(oscillator));
    memset(&clock, 0, sizeof(clock));

    switch (config->source) {
    case HAL_CLOCK_HSI:
        oscillator.OscillatorType = RCC_OSCILLATORTYPE_HSI;
        oscillator.HSIState = RCC_HSI_ON;
        oscillator.HSICalibrationValue = RCC_HSICALIBRATION_DEFAULT;
        if (HAL_RCC_OscConfig(&oscillator) != HAL_OK) {
            return HAL_ERROR;
        }
        target = HSI_VALUE;
        source = RCC_SYSCLKSOURCE_HSI;
        break;

    case HAL_CLOCK_HSE:
        oscillator.OscillatorType = RCC_OSCILLATORTYPE_HSE;
        oscillator.HSEState = RCC_HSE_ON;
        if (HAL_RCC_OscConfig(&oscillator) != HAL_OK) {
            return HAL_ERROR;
        }
        target = HSE_VALUE;
        source = RCC_SYSCLKSOURCE_HSE;
        break;

    case HAL_CLOCK_PLL:
        if (HSE_VALUE == 0U) {
            return HAL_NOT_SUPPORTED;
        }
        target = (config->pll_frequency != 0U) ? config->pll_frequency :
                                                 config->frequency;
        if (target == 0U) {
            target = 168000000U;
        }
        {
            /* 固定 VCO 输入 1MHz，P=2，Q=7（USB 48MHz）。 */
            uint32_t pll_m = HSE_VALUE / 1000000U;
            uint32_t pll_n;

            if (pll_m < 2U) {
                pll_m = 2U;
            }
            if (pll_m > 63U) {
                pll_m = 63U;
            }

            pll_n = (target * 2U) / 1000000U;
            if (pll_n < 50U) {
                pll_n = 50U;
            }
            if (pll_n > 432U) {
                pll_n = 432U;
            }

            oscillator.OscillatorType = RCC_OSCILLATORTYPE_HSE;
            oscillator.HSEState = RCC_HSE_ON;
            oscillator.PLL.PLLState = RCC_PLL_ON;
            oscillator.PLL.PLLSource = RCC_PLLSOURCE_HSE;
            oscillator.PLL.PLLM = pll_m;
            oscillator.PLL.PLLN = pll_n;
            oscillator.PLL.PLLP = RCC_PLLP_DIV2;
            oscillator.PLL.PLLQ = 7U;   /* F4 HAL 的 PLLQ 直接写 2..15 */
        }
        if (HAL_RCC_OscConfig(&oscillator) != HAL_OK) {
            return HAL_ERROR;
        }
        source = RCC_SYSCLKSOURCE_PLLCLK;
        break;

    case HAL_CLOCK_LSI:
        oscillator.OscillatorType = RCC_OSCILLATORTYPE_LSI;
        oscillator.LSIState = RCC_LSI_ON;
        return ros_cube_status(HAL_RCC_OscConfig(&oscillator));

    case HAL_CLOCK_LSE:
        oscillator.OscillatorType = RCC_OSCILLATORTYPE_LSE;
        oscillator.LSEState = RCC_LSE_ON;
        return ros_cube_status(HAL_RCC_OscConfig(&oscillator));

    default:
        return HAL_INVALID_PARAM;
    }

    /* 3.3V 供电：每 30MHz 需要 1 个等待周期。 */
    if (target <= 30000000U) {
        latency = FLASH_LATENCY_0;
    } else {
        uint32_t wait_states = (target - 1U) / 30000000U;
        if (wait_states > 15U) {
            wait_states = 15U;
        }
        latency = wait_states;
    }

    clock.ClockType = RCC_CLOCKTYPE_HCLK | RCC_CLOCKTYPE_SYSCLK |
                      RCC_CLOCKTYPE_PCLK1 | RCC_CLOCKTYPE_PCLK2;
    clock.SYSCLKSource = source;
    clock.AHBCLKDivider = RCC_SYSCLK_DIV1;
    clock.APB1CLKDivider = stm32_apb_divider(target, 42000000U);
    clock.APB2CLKDivider = stm32_apb_divider(target, 84000000U);

    return ros_cube_status(HAL_RCC_ClockConfig(&clock, latency));
}

/*
 * 查询当前总线频率（Hz）。
 * 参数：bus 为 CORE/AHB/APB1/APB2；APB3/APB4 在 F4 上不存在。
 * 返回：对应频率；未知总线返回 0。
 * 说明：F4 上 CORE 与 AHB 同频；APB 频率已是分频后的实际值，
 *       而定时器时钟在 APB 分频 != 1 时是对应 PCLK 的 2 倍。
 */
uint32_t hal_clock_get_frequency(hal_clock_bus_e bus)
{
    switch (bus) {
    case HAL_CLOCK_CORE:
    case HAL_CLOCK_AHB:
        return HAL_RCC_GetHCLKFreq();
    case HAL_CLOCK_APB1:
        return HAL_RCC_GetPCLK1Freq();
    case HAL_CLOCK_APB2:
        return HAL_RCC_GetPCLK2Freq();
    case HAL_CLOCK_APB3:
    case HAL_CLOCK_APB4:
    default:
        return 0U;
    }
}

/*
 * 通用外设时钟使能接口（占位）。
 * 返回：peripheral 为空返回 HAL_INVALID_PARAM，否则恒返回 HAL_NOT_SUPPORTED。
 * 说明：F4 的外设门控由 RCC_AHBxENR/APBxENR 的独立位控制，
 *       无法从 void* 指针安全推导出对应位，必须由驱动显式调用
 *       __HAL_RCC_xxx_CLK_ENABLE()。
 */
int hal_clock_enable(void *peripheral)
{
    if (peripheral == NULL) {
        return HAL_INVALID_PARAM;
    }
    /* 外设时钟需由具体驱动通过 __HAL_RCC_xxx_CLK_ENABLE() 打开。 */
    return HAL_NOT_SUPPORTED;
}

/*
 * 通用外设时钟关闭接口（占位）。
 * 返回：peripheral 为空返回 HAL_INVALID_PARAM，否则恒返回 HAL_NOT_SUPPORTED。
 * 说明：同 hal_clock_enable，需驱动直接操作 __HAL_RCC_xxx_CLK_DISABLE()。
 */
int hal_clock_disable(void *peripheral)
{
    if (peripheral == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_NOT_SUPPORTED;
}


#endif /* ROS_STM32_F4 */
