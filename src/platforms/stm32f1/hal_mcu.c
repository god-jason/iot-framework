/*
 * hal_mcu.c - STM32F1 CORE / PLATFORM 适配（纯寄存器）
 */

#if defined(ROS_STM32_F1)

#include "hal.h"
#include "ros.h"
#include "stm32f10x.h"

#include <string.h>

#ifndef ROS_STM32_FLASH_SIZE
#define ROS_STM32_FLASH_SIZE (128U * 1024U)
#endif

#ifndef ROS_STM32_SRAM_SIZE
#define ROS_STM32_SRAM_SIZE (20U * 1024U)
#endif

uint32_t hal_get_capabilities(hal_device_type_e type, uint8_t instance)
{
    HAL_UNUSED(instance);

    switch (type) {
    case HAL_DEVICE_GPIO:
        return 0U;
    case HAL_DEVICE_UART:
        return HAL_CAP_IT;
    case HAL_DEVICE_SPI:
        return 0U;
    case HAL_DEVICE_I2C:
        return 0U;
    case HAL_DEVICE_CAN:
        return HAL_CAP_IT;
    case HAL_DEVICE_ADC:
        return HAL_CAP_IT;
    case HAL_DEVICE_DAC:
        return 0U;
    case HAL_DEVICE_PWM:
        return 0U;
    case HAL_DEVICE_TIMER:
        return HAL_CAP_IT;
    case HAL_DEVICE_FLASH:
        return HAL_FLASH_FLAG_READ | HAL_FLASH_FLAG_WRITE |
               HAL_FLASH_FLAG_ERASE;
    case HAL_DEVICE_USB:
    case HAL_DEVICE_ETH:
    default:
        return 0U;
    }
}

int hal_init(void)
{
    return HAL_OK;
}

int hal_deinit(void)
{
    return HAL_OK;
}

int hal_get_info(hal_mcu_info_t *info)
{
    if (info == NULL) {
        return HAL_INVALID_PARAM;
    }

    memset(info, 0, sizeof(*info));
    info->family = HAL_MCU_STM32F1;
    info->core_clock = SystemCoreClock;
    info->ahb_clock = SystemCoreClock;
    info->apb1_clock = SystemCoreClock / 2U;
    info->apb2_clock = SystemCoreClock;
    info->flash_size = ROS_STM32_FLASH_SIZE;
    info->sram_size = ROS_STM32_SRAM_SIZE;
    return HAL_OK;
}

/*
 * 微秒延时：直接以 DWT 周期计数器计时，首次调用时使能 CYCCNT。
 * 不能依赖 ros_port_trace_time_us()：F1 侧若链接到毫秒精度的弱实现，
 * 差值恒为 1000 的整数倍，`(diff < us)` 永远成立会死循环。
 * 另加空转上限兜底：万一 CYCCNT 不计数也不会把调用者永久卡住。
 */
void hal_delay_us(uint32_t us)
{
    uint32_t cycles;
    uint32_t start;
    uint32_t spin;

    if (us == 0U) {
        return;
    }

    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) == 0U) {
        CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
        DWT->CYCCNT = 0U;
        DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    }

    cycles = us * (SystemCoreClock / 1000000U);
    if (cycles == 0U) {
        cycles = us;
    }

    start = DWT->CYCCNT;
    /* 每次循环约 5 周期，cycles*8 次已远超所需时间，仅用于兜底 */
    for (spin = cycles * 8U; spin != 0U; spin--) {
        if ((uint32_t)(DWT->CYCCNT - start) >= cycles) {
            return;
        }
    }
}

#endif /* ROS_STM32_F1 */
