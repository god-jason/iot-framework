/*
 * hal_pwr.c - STM32H7 PWR HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 使能 PWR 外设时钟。H7 的电压调节/低功耗控制寄存器位于 PWR（APB4 域），
 * 未开时钟时写寄存器无效且不报错，因此调压、进低功耗前必须先调用本函数。
 * 返回 HAL_OK。 */
int hal_pwr_init(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    return HAL_OK;
}

/* 进入低功耗模式，统一用 WFI 指令等待唤醒。
 * SLEEP：仅停 CPU 时钟，外设与主调压器保持（此处固定主调压器，忽略
 *         low_power_regulator 选项），唤醒延迟最短，任何中断均可唤醒。
 * STOP： 关闭内核与大部分外设时钟，由 low_power_regulator 选择主/低功耗
 *         调压器；唤醒后系统时钟会回落到 HSI，需重新配置时钟树。
 * STANDBY：断电域几乎全断，SRAM/寄存器内容丢失，唤醒等同一次复位，
 *         因此调用前必须把状态写入后备域或 Flash。
 * 前提：PWR 时钟已使能；STOP/STANDBY 前应把未用 GPIO 配为模拟以降低漏电。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_pwr_enter(const hal_pwr_config_t *config)
{
    uint32_t regulator;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }

    regulator = config->low_power_regulator ?
                PWR_LOWPOWERREGULATOR_ON : PWR_MAINREGULATOR_ON;

    switch (config->mode) {
    case HAL_PWR_MODE_SLEEP:
        HAL_PWR_EnterSLEEPMode(PWR_MAINREGULATOR_ON, PWR_SLEEPENTRY_WFI);
        break;
    case HAL_PWR_MODE_STOP:
        HAL_PWR_EnterSTOPMode(regulator, PWR_STOPENTRY_WFI);
        break;
    case HAL_PWR_MODE_STANDBY:
        HAL_PWR_EnterSTANDBYMode();
        break;
    default:
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 读取复位原因与唤醒标志。
 * reset_flags 的位定义：bit0 引脚复位、bit1 上电/掉电复位、bit2 软件复位、
 * bit3 独立看门狗、bit4 窗口看门狗、bit5 低功耗复位。
 * 注意：RCC 的复位标志是“粘滞”的，只有调用 hal_pwr_clear_flags() 才清除，
 * 因此本函数可重复调用，用于上电时识别上次复位来源。
 * 唤醒标志在 H7 上有 WU/WU1/SB 多种命名，按宏是否存在分别映射，避免不同
 * 子型号编译失败。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_pwr_get_status(hal_pwr_status_t *status)
{
    if (status == NULL) {
        return HAL_INVALID_PARAM;
    }

    status->reset_flags = 0U;
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_PINRST) != RESET) {
        status->reset_flags |= HAL_BIT(0);
    }
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_PORRST) != RESET) {
        status->reset_flags |= HAL_BIT(1);
    }
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_SFTRST) != RESET) {
        status->reset_flags |= HAL_BIT(2);
    }
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_IWDGRST) != RESET) {
        status->reset_flags |= HAL_BIT(3);
    }
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_WWDGRST) != RESET) {
        status->reset_flags |= HAL_BIT(4);
    }
    if (__HAL_RCC_GET_FLAG(RCC_FLAG_LPWRRST) != RESET) {
        status->reset_flags |= HAL_BIT(5);
    }

    status->wakeup_flags = 0U;
#ifdef PWR_FLAG_WU
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_WU) != RESET) {
        status->wakeup_flags |= HAL_BIT(0);
    }
#endif
#ifdef PWR_FLAG_WU1
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_WU1) != RESET) {
        status->wakeup_flags |= HAL_BIT(0);
    }
#endif
#ifdef PWR_FLAG_SB
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_SB) != RESET) {
        status->wakeup_flags |= HAL_BIT(1);
    }
#endif
    return HAL_OK;
}

/* 清除全部复位标志与唤醒标志。必须在读取并保存复位原因之后调用，
 * 否则后续无法区分本次上电是正常掉电还是看门狗复位。
 * 返回 HAL_OK。 */
int hal_pwr_clear_flags(void)
{
    __HAL_RCC_CLEAR_RESET_FLAGS();
#ifdef PWR_FLAG_WU
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_WU);
#endif
#ifdef PWR_FLAG_WU1
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_WU1);
#endif
#ifdef PWR_FLAG_SB
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_SB);
#endif
    return HAL_OK;
}


#endif /* ROS_STM32_H7 */
