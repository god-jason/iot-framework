/*
 * hal_rng.c - STM32H7 RNG HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* RNG 在 H7 上是单实例外设，所有 hal_rng_t 句柄共享这一个 Cube 句柄，
 * 因此不允许多个句柄同时 init（第二次会返回 HAL_ALREADY_INIT）。
 * 该句柄必须常驻：HAL 的随机数状态与错误计数保存在其中。 */
static RNG_HandleTypeDef s_stm32_rng;

/* 初始化 RNG：开启时钟错误检测（CED），使能 RNG 外设时钟后调用 HAL_RNG_Init()。
 * 前提：RTC/时钟树中已为 RNG 选择内核时钟（H7 通常取 PLL2Q 的 48MHz 或
 * HSI48），时钟不稳会触发种子错误（SE）并导致取数失败。
 * CED 打开后，若检测到时钟异常 HAL 会置错误并拒绝输出，避免返回可预测的
 * “随机数”。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_ERROR。 */
int hal_rng_init(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    memset(&s_stm32_rng, 0, sizeof(s_stm32_rng));
    s_stm32_rng.Instance = RNG;
    s_stm32_rng.Init.ClockErrorDetection = RNG_CED_ENABLE;
    __HAL_RCC_RNG_CLK_ENABLE();

    if (HAL_RNG_Init(&s_stm32_rng) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 关闭 RNG 并复位句柄；不关闭 RNG 外设时钟（由板级统一管理）。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_rng_deinit(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    (void)HAL_RNG_DeInit(&s_stm32_rng);
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 取一个 32 位随机数。HAL 内部会等待 DRDY 并在种子错误时自动重新初始化，
 * 因此该调用可能阻塞若干个 RNG 时钟周期；不要在硬实时中断中长时间循环调用。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_rng_get(hal_rng_t *handle, uint32_t *value)
{
    if ((handle == NULL) || (value == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_RNG_GenerateRandomNumber(&s_stm32_rng, value));
}

/* 填充任意长度的随机字节缓冲。
 * 硬件每次只产出 32 位，故按 4 字节为一组取数后拼接；尾部不足 4 字节时
 * 再取一个 32 位值并只拷贝剩余字节，避免越界写。字节序与内存原生布局一致。
 * 性能：length/4 次硬件取数，长缓冲会明显耗时，且失败时已写入的部分保留。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR（取数失败）。 */
int hal_rng_generate(hal_rng_t *handle, void *buffer,
                                size_t length)
{
    uint8_t *bytes = (uint8_t *)buffer;
    size_t offset = 0U;

    if ((handle == NULL) || (buffer == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    while (offset + 4U <= length) {
        uint32_t value;
        if (HAL_RNG_GenerateRandomNumber(&s_stm32_rng, &value) != HAL_OK) {
            return HAL_ERROR;
        }
        memcpy(bytes + offset, &value, 4U);
        offset += 4U;
    }

    if (offset < length) {
        uint32_t value;
        size_t remaining = length - offset;
        if (HAL_RNG_GenerateRandomNumber(&s_stm32_rng, &value) != HAL_OK) {
            return HAL_ERROR;
        }
        memcpy(bytes + offset, &value, remaining);
    }
    return HAL_OK;
}


#endif /* ROS_STM32_H7 */
