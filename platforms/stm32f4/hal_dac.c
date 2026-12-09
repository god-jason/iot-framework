/*
 * hal_dac.c - STM32F4 DAC HAL 适配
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
 * 把 1/2 通道号映射为 Cube 的 DAC_CHANNEL_x 枚举。
 * 说明：Cube 用不同的枚举值而非位掩码区分通道，非法通道号按通道 1 处理。
 */
static uint32_t stm32_dac_channel(uint8_t channel)
{
    return (channel == 2U) ? DAC_CHANNEL_2 : DAC_CHANNEL_1;
}

/*
 * 把对齐方式映射为 DAC_ALIGN_x。
 * 说明：8 位右对齐时数据写入 DHR8RD，12 位左右对齐决定写入 12 位数据的高/低段；
 *       默认按 12 位右对齐（数据占 DHR 的低 12 位）。
 */
static uint32_t stm32_dac_alignment(hal_dac_alignment_e alignment)
{
    switch (alignment) {
    case HAL_DAC_ALIGN_8BIT:
        return DAC_ALIGN_8B_R;
    case HAL_DAC_ALIGN_12BIT_LEFT:
        return DAC_ALIGN_12B_L;
    case HAL_DAC_ALIGN_12BIT_RIGHT:
    default:
        return DAC_ALIGN_12B_R;
    }
}

/*
 * 初始化一路 DAC（通道 1/2）。
 * 返回：HAL_OK；handle 已初始化返回 HAL_ALREADY_INIT；通道非法返回
 *       HAL_INVALID_PARAM；Cube 初始化失败返回 HAL_ERROR。
 * 前提：调用前需使能 DAC 时钟（APB1）并把 PA4/PA5 配成模拟模式，
 *       handle->base.instance 必须指向已填好 Instance 的 DAC 句柄。
 * 约束：触发源为 NONE，只能用 hal_dac_write 软件写值更新输出；
 *       输出缓冲使能可增强驱动能力，但输出范围被限制在约 0.2V~VDDA-0.2V。
 */
int hal_dac_init(hal_dac_t *handle,
                            const hal_dac_config_t *config)
{
    DAC_HandleTypeDef *hdac;
    DAC_ChannelConfTypeDef channel_config;
    uint32_t channel;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if ((config->channel != 1U) && (config->channel != 2U)) {
        return HAL_INVALID_PARAM;
    }

    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if ((hdac == NULL) || (hdac->Instance == NULL)) {
        return HAL_NOT_READY;
    }

    if (HAL_DAC_Init(hdac) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    channel = stm32_dac_channel(config->channel);
    memset(&channel_config, 0, sizeof(channel_config));
    channel_config.DAC_Trigger = DAC_TRIGGER_NONE;
    channel_config.DAC_OutputBuffer = DAC_OUTPUTBUFFER_ENABLE;

    if (HAL_DAC_ConfigChannel(hdac, &channel_config, channel) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 关闭 DAC 并把状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 */
int hal_dac_deinit(hal_dac_t *handle)
{
    DAC_HandleTypeDef *hdac;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if (hdac != NULL) {
        (void)HAL_DAC_DeInit(hdac);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 使能 DAC 通道输出（置 ENx 位），输出即开始跟随 DHR 中的值。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 */
int hal_dac_start(hal_dac_t *handle)
{
    DAC_HandleTypeDef *hdac;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if (hdac == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(
        HAL_DAC_Start(hdac, stm32_dac_channel(handle->config.channel)));
}

/*
 * 关闭 DAC 通道输出。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 */
int hal_dac_stop(hal_dac_t *handle)
{
    DAC_HandleTypeDef *hdac;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if (hdac == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(
        HAL_DAC_Stop(hdac, stm32_dac_channel(handle->config.channel)));
}

/*
 * 软件写入一个输出码值（按初始化时的对齐方式解释）。
 * 参数：value 的有效位宽由对齐模式决定（8 位或 12 位），超出部分被寄存器截断。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 说明：写 DHR 后在下一次触发/更新时进入 DOR，这里是软件触发，立即生效。
 */
int hal_dac_write(hal_dac_t *handle, uint32_t value)
{
    DAC_HandleTypeDef *hdac;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if (hdac == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_DAC_SetValue(
        hdac, stm32_dac_channel(handle->config.channel),
        stm32_dac_alignment(handle->config.alignment), value));
}

/*
 * 用 DMA 持续输出缓冲区中的波形（音频/正弦表等）。
 * 参数：buffer 为输出码值数组，length 为要搬运的数据个数（非字节数）。
 * 返回：Cube 状态映射后的结果；参数非法返回 HAL_INVALID_PARAM。
 * 前提：必须先配置对应 DAC 通道的 DMA 流（DAC 有专用 DMA 请求号）并
 *       在 NVIC 中使能该流；要循环输出应把 DMA 设为 CIRCULAR。
 * 说明：HAL 原型要求非 const 指针，这里仅做类型转换，不会写入该缓冲区。
 */
int hal_dac_write_dma(hal_dac_t *handle,
                                 const uint32_t *buffer, size_t length)
{
    DAC_HandleTypeDef *hdac;

    if ((handle == NULL) || (buffer == NULL) || (length == 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hdac = (DAC_HandleTypeDef *)handle->base.instance;
    if (hdac == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_DAC_Start_DMA(
        hdac, stm32_dac_channel(handle->config.channel),
        (uint32_t *)(uintptr_t)buffer, (uint32_t)length,
        stm32_dac_alignment(handle->config.alignment)));
}


#endif /* ROS_STM32_F4 */
