/*
 * hal_i2s.c - STM32F4 I2S HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0/1 依次对应 I2S2(SPI2)/I2S3(SPI3)；
 * hal_i2s_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_I2S_COUNT    2U

static I2S_HandleTypeDef s_hi2s[STM32_I2S_COUNT];

static SPI_TypeDef *const s_i2s_inst[STM32_I2S_COUNT] = {
#ifdef SPI2
    [0] = SPI2,
#endif
#ifdef SPI3
    [1] = SPI3,
#endif
};

/*
 * 取指定编号的 I2S 静态句柄并填好 Instance。
 * 参数：instance 为 0/1，依次对应 SPI2(I2S2)/SPI3(I2S3)。
 * 返回：句柄指针；编号越界或实例不存在时返回 NULL。
 * 注意：I2S 与 SPI 复用同一组寄存器，使用前必须确保该 SPIx 未被当作 SPI 使用。
 */
static I2S_HandleTypeDef *stm32_i2s_instance(uint8_t instance)
{
    I2S_HandleTypeDef *hi2s;

    if ((instance >= STM32_I2S_COUNT) || (s_i2s_inst[instance] == NULL)) {
        return NULL;
    }
    hi2s = &s_hi2s[instance];
    memset(hi2s, 0, sizeof(*hi2s));
    hi2s->Instance = s_i2s_inst[instance];
    return hi2s;
}

/*
 * 初始化一路 I2S（全双工方向由 mode 决定主/从与收/发）。
 * 参数：config->id 选择 I2S2/I2S3；standard 为 Philips/MSB/LSB/PCM；
 *       data_size 为 16/24/32 位；sample_rate 为目标采样率；master_clock
 *       控制是否输出 MCK。
 * 返回：HAL_OK；已初始化返回 HAL_ALREADY_INIT；编号非法返回
 *       HAL_INVALID_PARAM；Cube 初始化失败返回 HAL_ERROR。
 * 时钟：I2S 的位时钟与 MCK 由 PLLI2S 分频得到，HAL_I2S_Init 只按 AudioFreq
 *       计算 I2SDIV/ODD，前提是 PLLI2S 已被配置成合适的 VCO 频率；
 *       本文件不配置 PLLI2S，需由用户 RCC 初始化保证。
 * 约束：CPOL 固定为低（I2S 空闲时时钟为低）；PCM 使用 PCM_SHORT 帧格式；
 *       长帧 PCM 与 24 位左对齐等特殊对齐方式需要额外配置，超出本适配范围。
 */
int hal_i2s_init(hal_i2s_t *handle,
                            const hal_i2s_config_t *config)
{
    I2S_HandleTypeDef *hi2s;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    hi2s = stm32_i2s_instance(config->id);
    if (hi2s == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = hi2s;

    switch (config->mode) {
    case HAL_I2S_MODE_MASTER_RX:
        hi2s->Init.Mode = I2S_MODE_MASTER_RX;
        break;
    case HAL_I2S_MODE_SLAVE_TX:
        hi2s->Init.Mode = I2S_MODE_SLAVE_TX;
        break;
    case HAL_I2S_MODE_SLAVE_RX:
        hi2s->Init.Mode = I2S_MODE_SLAVE_RX;
        break;
    case HAL_I2S_MODE_MASTER_TX:
    default:
        hi2s->Init.Mode = I2S_MODE_MASTER_TX;
        break;
    }

    switch (config->standard) {
    case HAL_I2S_STANDARD_MSB:
        hi2s->Init.Standard = I2S_STANDARD_MSB;
        break;
    case HAL_I2S_STANDARD_LSB:
        hi2s->Init.Standard = I2S_STANDARD_LSB;
        break;
    case HAL_I2S_STANDARD_PCM:
        hi2s->Init.Standard = I2S_STANDARD_PCM_SHORT;
        break;
    case HAL_I2S_STANDARD_PHILIPS:
    default:
        hi2s->Init.Standard = I2S_STANDARD_PHILIPS;
        break;
    }

    switch (config->data_size) {
    case HAL_I2S_DATA_24BIT:
        hi2s->Init.DataFormat = I2S_DATAFORMAT_24B;
        break;
    case HAL_I2S_DATA_32BIT:
        hi2s->Init.DataFormat = I2S_DATAFORMAT_32B;
        break;
    case HAL_I2S_DATA_16BIT:
    default:
        hi2s->Init.DataFormat = I2S_DATAFORMAT_16B;
        break;
    }

    hi2s->Init.MCLKOutput = config->master_clock ?
                            I2S_MCLKOUTPUT_ENABLE : I2S_MCLKOUTPUT_DISABLE;
    hi2s->Init.AudioFreq = config->sample_rate;
    hi2s->Init.CPOL = I2S_CPOL_LOW;

    if (HAL_I2S_Init(hi2s) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 关闭 I2S 并把状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：I2S 关闭会停止位时钟输出，从机侧（外部 DAC/Codec）随之静音。
 */
int hal_i2s_deinit(hal_i2s_t *handle)
{
    I2S_HandleTypeDef *hi2s;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s != NULL) {
        (void)HAL_I2S_DeInit(hi2s);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 阻塞发送音频数据。
 * 参数：length 为“数据帧数”而非字节数（Cube 按 16 位半字计数），
 *       16 位格式时半字数即帧数，24/32 位格式需按实际半字数传入。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 时序：传输由 I2S 位时钟驱动，耗时取决于采样率与帧数；
 *       主模式下若未启动外部 Codec，时钟仍会持续输出。
 */
int hal_i2s_transmit(hal_i2s_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    I2S_HandleTypeDef *hi2s;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_TX;
    status = HAL_I2S_Transmit(hi2s, (uint16_t *)data, (uint16_t)length,
                              timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 阻塞接收音频数据。
 * 参数：length 为数据帧数（同 hal_i2s_transmit 的计数方式）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 注意：从机模式下必须已有外部主设备提供位时钟/帧同步，否则会一直阻塞至超时。
 */
int hal_i2s_receive(hal_i2s_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    I2S_HandleTypeDef *hi2s;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_RX;
    status = HAL_I2S_Receive(hi2s, (uint16_t *)data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 以 DMA 方式发送音频数据（适合连续音频流）。
 * 参数：length 为数据帧数；缓冲区在传输完成前不可复用。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：必须把 DMA 流挂到 hi2s->hdmatx 并使能 DMA 中断；循环模式配合
 *       半传输/传输完成回调可实现双缓冲无缝播放。
 */
int hal_i2s_transmit_dma(hal_i2s_t *handle,
                                    const void *data, size_t length)
{
    I2S_HandleTypeDef *hi2s;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_I2S_Transmit_DMA(hi2s, (uint16_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX;
    }
    return ros_cube_status(status);
}

/*
 * 以 DMA 方式接收音频数据。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：hi2s->hdmarx 必须已关联 DMA 流并使能中断。
 */
int hal_i2s_receive_dma(hal_i2s_t *handle, void *data,
                                   size_t length)
{
    I2S_HandleTypeDef *hi2s;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_I2S_Receive_DMA(hi2s, (uint16_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_RX;
    }
    return ros_cube_status(status);
}

/*
 * 通过 DeInit + Init 强制复位 I2S 外设。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 用途：DMA 传输卡死或 OVR/UDR 错误后恢复；会短暂中断音频输出。
 */
int hal_i2s_abort(hal_i2s_t *handle)
{
    I2S_HandleTypeDef *hi2s;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hi2s = (I2S_HandleTypeDef *)handle->base.instance;
    if (hi2s == NULL) {
        return HAL_NOT_READY;
    }

    (void)HAL_I2S_DeInit(hi2s);
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_I2S_Init(hi2s));
}


#endif /* ROS_STM32_F4 */
