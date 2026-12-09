/*
 * hal_dac.c - STM32H7 DAC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 把 1/2 通道号映射为 Cube 的 DAC_CHANNEL_x 编码。
 * 每片 DAC 只有两个通道，编号非法时按通道 1 处理（上层已做参数校验）。 */
static uint32_t stm32_dac_channel(uint8_t channel)
{
    return (channel == 2U) ? DAC_CHANNEL_2 : DAC_CHANNEL_1;
}

/* 把公共对齐枚举映射为 DAC_ALIGN_x。
 * 8 位模式只写数据寄存器低 8 位（右对齐）；12 位左对齐用于让高位对齐到
 * 16 位字，方便与外部 16 位 DAC 格式兼容；默认 12 位右对齐。 */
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

/* 初始化 DAC 通道：调用 HAL_DAC_Init() 后按通道配置触发源、输出缓冲与
 * 高频接口模式。句柄（含 Instance）必须由板级在调用前填入 handle->base.instance。
 * 前提：DAC 外设时钟、对应 GPIO 已配为模拟模式，且 VREF+ 已正确供电。
 * 触发源固定为 DAC_TRIGGER_NONE（软件写 DHR 立即生效）；输出缓冲使能可降低
 * 输出阻抗、提高驱动能力，但会牺牲轨到轨附近约 0.2V 的摆幅。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_NOT_READY / HAL_ERROR。 */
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
    /* H7 独有：关闭高频接口模式（普通 GPIO 输出）。 */
    channel_config.DAC_HighFrequency =
        DAC_HIGH_FREQUENCY_INTERFACE_MODE_DISABLE;

    if (HAL_DAC_ConfigChannel(hdac, &channel_config, channel) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 关闭 DAC 并复位，句柄状态回到 RESET；不改变引脚模式与 VREF 供电。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 使能 DAC 通道（置 EN 位），之后写 DHR 才会改变模拟输出。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 关闭 DAC 通道输出（清 EN 位），输出进入高阻，引脚电平由外部电路决定。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 写入一次转换值：按配置的对齐方式把 value 放入 DHR，硬件在更新事件后
 * 搬到输出寄存器。无触发源时写入即刻生效，输出更新存在 1 个 APB 周期级延迟。
 * 要求通道已 start 且 value 不得超过所选对齐的有效位宽。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 以 DMA 方式连续输出 buffer 中的 length 个采样点。
 * 约束：DMA 只负责把数据搬到 DHR，采样点的更新仍需触发事件；当前初始化
 * 使用 DAC_TRIGGER_NONE，因此实际连续波形输出还需板级把触发源改为
 * TIMx TRGO 等，否则只会输出第一个点。buffer 必须保持有效直到传输结束，
 * 且地址需满足 DMA 访问对齐要求（传输宽度按对齐方式解释）。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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


#endif /* ROS_STM32_H7 */
