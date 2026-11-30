/*
 * hal_crc.c - STM32F4 CRC（纯硬件加速）
 *
 * F4 的 CRC 单元固定 poly 0x04C11DB7、初值 0xFFFFFFFF，按 32 位字 MSB-first
 * 计算，不支持其它多项式/位宽/初值，也没有 INIT 装载寄存器。因此本实现只
 * 接受 CRC-32/IEEE 配置，且数据长度必须为 4 字节整数倍，全部计算交给
 * Cube HAL 的 CRC 外设完成，不提供软件回退：
 *   - 配置不匹配            -> HAL_NOT_SUPPORTED
 *   - 长度不是 4 的倍数      -> HAL_NOT_SUPPORTED
 *   - CRC 外设正被占用      -> HAL_BUSY
 *
 * 反射算法与硬件非反射单元之间的换算：
 *   每个小端 32 位字整体反转位序（__RBIT）后写入 CRC->DR；
 *   最终把硬件结果再反转位序，并异或配置的 xor_output。
 *
 * 当前仅用于 crcbench 性能对比，crc32() 自身是纯软件实现。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#define STM32_CRC32_POLY        0x04C11DB7U
#define STM32_CRC32_INIT        0xFFFFFFFFU

/* 批量送字：HAL_CRC_Accumulate 每次调用有固定开销，按字调用会淹没 CRC 运算 */
#define STM32_CRC32_BATCH_WORDS 16U

/* CRC 外设是全局共享资源：#busy 时其它调用返回 HAL_BUSY */
static volatile uint32_t s_crc32_hw_busy;
static CRC_HandleTypeDef s_crc_hw;
static bool s_crc_hw_ready;

/* 仅支持 CRC-32/IEEE 的硬件能力 */
static bool stm32_crc32_hw_compatible(const hal_crc_config_t *config)
{
    return (config->width == HAL_CRC_WIDTH_32) &&
           (config->polynomial == STM32_CRC32_POLY) &&
           (config->initial_value == STM32_CRC32_INIT) &&
           config->input_reverse &&
           config->output_reverse &&
           ((config->xor_output == 0U) || (config->xor_output == 0xFFFFFFFFU));
}

/* 抢占用标记：只屏蔽极短的一段，计算期间允许中断 */
static bool stm32_crc32_hw_lock(void)
{
    uint32_t primask = __get_PRIMASK();

    __disable_irq();
    if (s_crc32_hw_busy != 0U) {
        if (primask == 0U) {
            __enable_irq();
        }
        return false;
    }
    s_crc32_hw_busy = 1U;
    if (primask == 0U) {
        __enable_irq();
    }
    return true;
}

static void stm32_crc32_hw_unlock(void)
{
    s_crc32_hw_busy = 0U;
}

int hal_crc_init(hal_crc_t *handle, const hal_crc_config_t *config)
{
    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (!stm32_crc32_hw_compatible(config)) {
        return HAL_NOT_SUPPORTED;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

int hal_crc_reset(hal_crc_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

int hal_crc_calculate(hal_crc_t *handle, const void *data,
                      size_t length, uint32_t *result)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t batch[STM32_CRC32_BATCH_WORDS];
    size_t words;
    uint32_t crc;

    if ((handle == NULL) || (result == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if ((length > 0U) && (data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if ((length & 3U) != 0U) {
        return HAL_NOT_SUPPORTED;       /* 硬件只按 32 位字处理 */
    }

    if (!stm32_crc32_hw_lock()) {
        return HAL_BUSY;
    }

    __HAL_RCC_CRC_CLK_ENABLE();
    if (!s_crc_hw_ready) {
        s_crc_hw.Instance = CRC;
        s_crc_hw.State = HAL_CRC_STATE_RESET;
        if (HAL_CRC_Init(&s_crc_hw) != HAL_OK) {
            stm32_crc32_hw_unlock();
            return HAL_ERROR;
        }
        s_crc_hw_ready = true;
    }

    /* 复位后 CRC_DR = 0xFFFFFFFF（CRC-32 初值） */
    __HAL_CRC_DR_RESET(&s_crc_hw);
    crc = STM32_CRC32_INIT;

    words = length / 4U;
    while (words > 0U) {
        uint32_t n = (words > STM32_CRC32_BATCH_WORDS) ? STM32_CRC32_BATCH_WORDS
                                                        : (uint32_t)words;
        uint32_t i;

        for (i = 0U; i < n; i++) {
            uint32_t raw = (uint32_t)p[0] |
                           ((uint32_t)p[1] << 8) |
                           ((uint32_t)p[2] << 16) |
                           ((uint32_t)p[3] << 24);

            batch[i] = __RBIT(raw);
            p += 4U;
        }
        crc = HAL_CRC_Accumulate(&s_crc_hw, batch, n);
        words -= n;
    }

    *result = __RBIT(crc) ^ handle->config.xor_output;
    stm32_crc32_hw_unlock();
    return HAL_OK;
}

int hal_crc_deinit(hal_crc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

#endif /* ROS_STM32_F4 */
