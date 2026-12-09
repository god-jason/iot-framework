/*
 * hal_crc.c - STM32H7 CRC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 本模块为纯软件位运算 CRC，不占用 H7 的 CRC 硬件外设，因此对时钟、
 * 引脚、中断均无前提要求，可在任意上下文调用（仅需数据区可读）。 */

/* 按位宽生成掩码，用于把多项式、初值、结果裁剪到有效位。 */
static uint32_t stm32_crc_mask(uint32_t width)
{
    if (width == 8U) {
        return 0x000000FFU;
    }
    if (width == 16U) {
        return 0x0000FFFFU;
    }
    return 0xFFFFFFFFU;
}

/* 位反转：把 value 的低 bits 位左右镜像。
 * 用于 CRC 参数中的输入/输出反射（如 CRC-32/MPEG-2 与 CRC-32 的差别），
 * 逐位循环实现，与硬件 CRC 的 REFIN/REFOUT 语义等价。 */
static uint32_t stm32_crc_reflect(uint32_t value, uint32_t bits)
{
    uint32_t result = 0U;
    uint32_t i;

    for (i = 0U; i < bits; i++) {
        result <<= 1U;
        result |= (value & 1U);
        value >>= 1U;
    }
    return result;
}

/* 初始化 CRC 会话：校验位宽（8/16/32）合法后仅记录参数，不触碰硬件。
 * 多项式、初值、输入/输出反射与异或输出都保存在 handle->config 中，
 * 由 hal_crc_calculate() 按参数逐次计算，因此可在多处并发复用不同实例。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT。 */
int hal_crc_init(hal_crc_t *handle,
                            const hal_crc_config_t *config)
{
    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if ((config->width != HAL_CRC_WIDTH_8) &&
        (config->width != HAL_CRC_WIDTH_16) &&
        (config->width != HAL_CRC_WIDTH_32)) {
        return HAL_INVALID_PARAM;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 复位会话状态以便重新开始一次计算；不清除 config（多项式等参数保留）。
 * 返回 HAL_OK / HAL_NOT_READY（未初始化时）。 */
int hal_crc_reset(hal_crc_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 对 data 的 length 字节做一次完整 CRC 计算，结果写入 *result。
 * 算法为逐位（MSB first）的通用 CRC：按位宽选择异或入位的位置
 * （8 位取 bit7、16 位取 bit15、32 位取 bit31），每字节循环 8 次。
 * 输入反射在按字节喂入前完成，输出反射与异或输出在最后统一处理，
 * 与常见参数表（如 CRC-16/MODBUS、CRC-32/ISO-HDLC）可一一对应。
 * 约束：length 非 0 时 data 必须有效；计算是 CPU 密集的，长数据会阻塞
 * 调用上下文，硬实时路径应避免在中断中调用。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY。 */
int hal_crc_calculate(hal_crc_t *handle, const void *data,
                                 size_t length, uint32_t *result)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t width;
    uint32_t mask;
    uint32_t polynomial;
    uint32_t crc;
    size_t i;
    uint32_t bit;

    if ((handle == NULL) || (result == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if ((length > 0U) && (data == NULL)) {
        return HAL_INVALID_PARAM;
    }

    width = (uint32_t)handle->config.width;
    mask = stm32_crc_mask(width);
    polynomial = handle->config.polynomial & mask;
    crc = handle->config.initial_value & mask;

    for (i = 0U; i < length; i++) {
        uint32_t byte = bytes[i];

        if (handle->config.input_reverse) {
            byte = stm32_crc_reflect(byte, 8U);
        }

        if (width == 8U) {
            crc ^= byte;
            for (bit = 0U; bit < 8U; bit++) {
                if ((crc & 0x80U) != 0U) {
                    crc = ((crc << 1U) ^ polynomial) & 0xFFU;
                } else {
                    crc = (crc << 1U) & 0xFFU;
                }
            }
        } else if (width == 16U) {
            crc ^= (byte << 8U);
            for (bit = 0U; bit < 8U; bit++) {
                if ((crc & 0x8000U) != 0U) {
                    crc = ((crc << 1U) ^ polynomial) & 0xFFFFU;
                } else {
                    crc = (crc << 1U) & 0xFFFFU;
                }
            }
        } else {
            crc ^= (byte << 24U);
            for (bit = 0U; bit < 8U; bit++) {
                if ((crc & 0x80000000U) != 0U) {
                    crc = (crc << 1U) ^ polynomial;
                } else {
                    crc <<= 1U;
                }
            }
        }
    }

    if (handle->config.output_reverse) {
        crc = stm32_crc_reflect(crc, width);
    }
    crc ^= handle->config.xor_output;
    *result = crc & mask;
    return HAL_OK;
}

/* 关闭会话：仅把状态置回 RESET，无硬件资源需要释放。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_crc_deinit(hal_crc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}


#endif /* ROS_STM32_H7 */
