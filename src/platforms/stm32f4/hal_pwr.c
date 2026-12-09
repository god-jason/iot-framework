/*
 * hal_pwr.c - STM32F4 PWR HAL 适配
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
 * 使能 PWR 外设时钟。
 * 返回：固定 HAL_OK。
 * 前提：访问 PWR_CR/CSR（进入低功耗、读唤醒标志）前必须先调用；
 *       该时钟在 APB1 上，关闭后相关寄存器写入无效。
 */
int hal_pwr_init(void)
{
    __HAL_RCC_PWR_CLK_ENABLE();
    return HAL_OK;
}

/*
 * 进入指定低功耗模式（WFI 方式等待中断唤醒）。
 * 参数：mode 为 SLEEP/STOP/STANDBY；low_power_regulator 只对 STOP 生效
 *       （STANDBY 恒为低功耗稳压器，SLEEP 使用主稳压器）。
 * 返回：HAL_OK（返回值表示进入流程已执行，唤醒后的执行点仍在调用处）；
 *       未知模式返回 HAL_INVALID_PARAM。
 * 时钟：STOP 模式会关闭 HSI/HSE/PLL，唤醒后系统时钟被复位为 HSI，
 *       必须重新配置 PLL；STANDBY 唤醒等同一次复位（回到启动流程）。
 * 中断：进入前需清挂起请求并保证有唤醒源；STOP 下除 EXTI 外大多数外设停摆。
 */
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

/*
 * 读取复位源与唤醒标志。
 * 参数：status->reset_flags 按位表示：bit0 引脚复位、bit1 上电/掉电复位、
 *       bit2 软件复位、bit3 独立看门狗、bit4 窗口看门狗、bit5 低功耗复位；
 *       status->wakeup_flags bit0 为 WUF（唤醒事件）、bit1 为待机唤醒。
 * 返回：HAL_OK；status 为空返回 HAL_INVALID_PARAM。
 * 注意：RCC_CSR 中的标志只能整体清除，读完需调用 hal_pwr_clear_flags。
 */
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
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_WU) != RESET) {
        status->wakeup_flags |= HAL_BIT(0);
    }
#ifdef PWR_FLAG_SB
    if (__HAL_PWR_GET_FLAG(PWR_FLAG_SB) != RESET) {
        status->wakeup_flags |= HAL_BIT(1);
    }
#endif
    return HAL_OK;
}

/*
 * 清除全部复位标志以及唤醒标志。
 * 返回：固定 HAL_OK。
 * 注意：宏会清空 RCC_CSR 的整套复位标志，若上层还需区分复位来源，
 *       必须在调用本函数之前先读走标志。
 */
int hal_pwr_clear_flags(void)
{
    __HAL_RCC_CLEAR_RESET_FLAGS();
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_WU);
#ifdef PWR_FLAG_SB
    __HAL_PWR_CLEAR_FLAG(PWR_FLAG_SB);
#endif
    return HAL_OK;
}


#endif /* ROS_STM32_F4 */
