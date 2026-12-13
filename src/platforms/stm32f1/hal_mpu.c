/*
 * hal_mpu.c - STM32F1（Cortex-M3，无 MPU）空实现
 *
 * STM32F103 的 Cortex-M3 内核不带 MPU，这里保留与其它平台一致的接口，
 * 全部返回 HAL_NOT_SUPPORTED / false：
 *   - 内核据此回退到栈底魔数校验（ROS_USE_STACK_CHECK）；
 *   - 上层代码无需按平台做条件编译。
 */

#include "hal.h"

/* MPU 是否可用：Cortex-M3 无 MPU，恒为 false */
bool hal_mpu_is_supported(void)
{
    return false;
}

/* 使能 MPU：无硬件，返回不支持 */
int hal_mpu_init(void)
{
    return HAL_NOT_SUPPORTED;
}

/* 守护栈底：无硬件，返回不支持（调用方回退到软件校验） */
int hal_mpu_guard_stack(const void *stack_base)
{
    (void)stack_base;
    return HAL_NOT_SUPPORTED;
}

/* 解除守护：无硬件，返回不支持 */
int hal_mpu_unguard_stack(const void *stack_base)
{
    (void)stack_base;
    return HAL_NOT_SUPPORTED;
}

/* 已守护段数：恒为 0 */
uint32_t hal_mpu_guard_count(void)
{
    return 0U;
}
