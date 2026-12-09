/*
 * hal_adc.c - STM32F4 ADC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 ADC1/ADC2/ADC3；
 * hal_adc_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_ADC_COUNT    3U

static ADC_HandleTypeDef s_hadc[STM32_ADC_COUNT];

static ADC_TypeDef *const s_adc_inst[STM32_ADC_COUNT] = {
    [0] = ADC1,
#ifdef ADC2
    [1] = ADC2,
#endif
#ifdef ADC3
    [2] = ADC3,
#endif
};

/*
 * 取指定编号的 ADC 静态句柄并填好 Instance。
 * 参数：instance 为 0..2，依次对应 ADC1/ADC2/ADC3。
 * 返回：句柄指针；编号越界或该 ADC 在芯片上不存在时返回 NULL。
 * 注意：每次调用都会 memset 句柄，只能在 ADC 停止运行时调用。
 */
static ADC_HandleTypeDef *stm32_adc_instance(uint8_t instance)
{
    ADC_HandleTypeDef *hadc;

    if ((instance >= STM32_ADC_COUNT) || (s_adc_inst[instance] == NULL)) {
        return NULL;
    }
    hadc = &s_hadc[instance];
    memset(hadc, 0, sizeof(*hadc));
    hadc->Instance = s_adc_inst[instance];
    return hadc;
}

/*
 * 初始化一片 ADC。
 * 参数：config->id 选择 ADC1..3，resolution/alignment/channel_count 决定
 *       Init 字段；handle 由调用者提供，实例由本文件静态分配。
 * 返回：HAL_OK；参数非法或分辨率不支持返回 HAL_INVALID_PARAM /
 *       HAL_NOT_SUPPORTED；Cube 初始化失败返回 HAL_ERROR。
 * 时钟：ADC 内核时钟固定为同步 PCLK2/4（ADC_CLOCK_SYNC_PCLK_DIV4），
 *       F4 不支持异步时钟；调用前需已使能 ADCx 时钟并把引脚配成模拟模式。
 * 约束：关闭连续转换与外部触发，仅支持软件启动单次转换；
 *       channel_count > 1 时打开扫描模式，此时需配合 DMA 或按 rank 读取。
 */
int hal_adc_init(hal_adc_t *handle,
                            const hal_adc_config_t *config)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    hadc = stm32_adc_instance(config->id);
    if (hadc == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = hadc;

    hadc->Init.ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4;
    switch (config->resolution) {
    case HAL_ADC_RESOLUTION_6BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_6B;
        break;
    case HAL_ADC_RESOLUTION_8BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_8B;
        break;
    case HAL_ADC_RESOLUTION_10BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_10B;
        break;
    case HAL_ADC_RESOLUTION_12BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_12B;
        break;
    default:
        return HAL_NOT_SUPPORTED;
    }
    hadc->Init.DataAlign = (config->alignment == HAL_ADC_ALIGN_LEFT) ?
                           ADC_DATAALIGN_LEFT : ADC_DATAALIGN_RIGHT;
    hadc->Init.ScanConvMode = (config->channel_count > 1U) ? ENABLE : DISABLE;
    hadc->Init.ContinuousConvMode = DISABLE;
    hadc->Init.DiscontinuousConvMode = DISABLE;
    hadc->Init.NbrOfDiscConversion = 0U;
    hadc->Init.ExternalTrigConv = ADC_SOFTWARE_START;
    hadc->Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    hadc->Init.DMAContinuousRequests = DISABLE;
    hadc->Init.EOCSelection = ADC_EOC_SINGLE_CONV;

    if (HAL_ADC_Init(hadc) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 关闭 ADC 并把公共状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：Cube 的 DeInit 会关闭 ADC 并使能位清零，之后需重新 init 才能转换。
 */
int hal_adc_deinit(hal_adc_t *handle)
{
    ADC_HandleTypeDef *hadc;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc != NULL) {
        (void)HAL_ADC_DeInit(hadc);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 配置规则组中的一个通道（通道号 + rank + 采样时间）。
 * 参数：config->rank 取 1..16，扫描模式下 rank 顺序即转换顺序；
 *       sample_time 为 0 时使用默认 56 个 ADC 时钟周期。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 硬件：采样时间越长，对高内阻信号源的采样越准确，但转换率越低。
 */
int hal_adc_config_channel(hal_adc_t *handle,
                                      const hal_adc_channel_config_t *config)
{
    ADC_HandleTypeDef *hadc;
    ADC_ChannelConfTypeDef channel_config;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if ((config->rank == 0U) || (config->rank > 16U)) {
        return HAL_INVALID_PARAM;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }

    memset(&channel_config, 0, sizeof(channel_config));
    channel_config.Channel = config->channel;
    channel_config.Rank = config->rank;
    channel_config.SamplingTime = (config->sample_time == 0U) ?
                                  ADC_SAMPLETIME_56CYCLES :
                                  config->sample_time;
    return ros_cube_status(HAL_ADC_ConfigChannel(hadc, &channel_config));
}

/*
 * 软件触发启动规则组转换（非连续模式，一轮转换完成后自动停止）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 */
int hal_adc_start(hal_adc_t *handle)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_ADC_Start(hadc));
}

/*
 * 停止 ADC 转换并关闭 ADC 使能位。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 */
int hal_adc_stop(hal_adc_t *handle)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_ADC_Stop(hadc));
}

/*
 * 单通道阻塞式读取一次转换结果。
 * 参数：channel 为 ADC_CHANNEL_x；timeout 为轮询 EOC 的超时毫秒数。
 * 返回：HAL_OK 并写出原始码值；转换超时返回 HAL_TIMEOUT（*value 不变）。
 * 注意：内部把该通道重配为 rank 1，会覆盖此前的规则组配置，
 *       因此不能在扫描模式下用它逐通道读取。
 */
int hal_adc_read(hal_adc_t *handle, uint8_t channel,
                            uint32_t *value, uint32_t timeout)
{
    ADC_HandleTypeDef *hadc;
    ADC_ChannelConfTypeDef channel_config;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (value == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }

    memset(&channel_config, 0, sizeof(channel_config));
    channel_config.Channel = channel;
    channel_config.Rank = 1U;
    channel_config.SamplingTime = ADC_SAMPLETIME_56CYCLES;

    status = HAL_ADC_ConfigChannel(hadc, &channel_config);
    if (status != HAL_OK) {
        return ros_cube_status(status);
    }

    status = HAL_ADC_Start(hadc);
    if (status != HAL_OK) {
        return ros_cube_status(status);
    }

    status = HAL_ADC_PollForConversion(hadc, timeout);
    if (status == HAL_OK) {
        *value = HAL_ADC_GetValue(hadc);
    }
    (void)HAL_ADC_Stop(hadc);
    return ros_cube_status(status);
}

/*
 * 以中断方式启动转换：EOC 中断由用户的中断服务函数接管。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 注意：本适配未提供 ADC 回调分发，需用户在中断里自行读取 DR。
 */
int hal_adc_start_it(hal_adc_t *handle)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_ADC_Start_IT(hadc));
}

/*
 * 以 DMA 方式启动转换，转换结果按顺序写入 buffer。
 * 参数：buffer 为 uint32_t 数组，length 为转换次数（不是字节数）。
 * 返回：Cube 状态映射后的结果；参数非法返回 HAL_INVALID_PARAM。
 * 前提：用户必须预先初始化 DMA 流并挂到 hadc->DMA_Handle，
 *       同时使能对应 DMA 时钟；转换完成由 DMA 中断回调通知。
 */
int hal_adc_start_dma(hal_adc_t *handle,
                                 uint32_t *buffer, size_t length)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (buffer == NULL) || (length == 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_ADC_Start_DMA(hadc, buffer, (uint32_t)length));
}

/*
 * ADC 自校准接口（跨平台占位）。
 * 返回：恒为 HAL_NOT_SUPPORTED；STM32F4 的 ADC 没有 F1/F3 那样的
 *       硬件自校准流程，为保证上层 API 一致仅做降级处理。
 */
int hal_adc_calibrate(hal_adc_t *handle)
{
    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    /* STM32F4 的 ADC 没有硬件自校准，保持跨平台 API 一致返回不支持 */
    return HAL_NOT_SUPPORTED;
}

/*
 * 按当前分辨率返回 ADC 满量程码值（如 12 位返回 4095）。
 * 返回：未初始化或分辨率非法时返回 0；枚举值异常（>=32）返回 0xFFFFFFFF。
 * 说明：分辨率枚举值本身即为位数，故可用 1<<resolution 计算。
 */
uint32_t hal_adc_get_max_value(hal_adc_t *handle)
{
    uint32_t resolution;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return 0U;
    }
    resolution = (uint32_t)handle->config.resolution;
    if ((resolution == 0U) || (resolution >= 32U)) {
        return 0xFFFFFFFFU;
    }
    return (1UL << resolution) - 1U;
}


#endif /* ROS_STM32_F4 */
