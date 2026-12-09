/*
 * hal_adc.c - STM32H7 ADC HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 ADC1/ADC2/ADC3；
 * hal_adc_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* H7 最多集成 ADC1/ADC2/ADC3 三路，句柄表按该上限静态分配。 */
#define STM32_ADC_COUNT    3U

/* 每路 ADC 的 Cube 句柄。必须常驻静态区：HAL 内部保存其指针，
 * 中断/回调路径会再次访问，放在栈上会导致悬空。 */
static ADC_HandleTypeDef s_hadc[STM32_ADC_COUNT];

/* 编号到 ADC 外设基址的映射。芯片未集成的 ADC 由 #ifdef 裁掉并保持 NULL，
 * 取实例时统一按“编号越界或实例为空”判非法。 */
static ADC_TypeDef *const s_adc_inst[STM32_ADC_COUNT] = {
    [0] = ADC1,
#ifdef ADC2
    [1] = ADC2,
#endif
#ifdef ADC3
    [2] = ADC3,
#endif
};

/* 按 0 基编号取静态 ADC 句柄，并重置为仅含 Instance 的初态。
 * 每次 memset 可清除上一轮 HAL_ADC_Init 遗留的状态字段，避免重复初始化
 * 时的状态冲突；编号越界或该编号对应 ADC 不存在时返回 NULL。 */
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

/* 初始化一路 ADC：按 config->id 取静态句柄，配置时钟分频、分辨率、数据对齐、
 * 扫描模式与转换个数，最后调用 HAL_ADC_Init()。
 * 前提：对应 ADC 外设时钟以及所用引脚已由板级初始化为模拟模式。
 * 时钟：ADC 内核时钟取 AHB/4（ClockPrescaler = ADC_CLOCK_SYNC_PCLK_DIV4），
 * 选 16 位分辨率时须确认该频率不超过器件数据手册给的 ADC 时钟上限。
 * 采样默认按 64.5 周期处理以适配较高源阻抗；软件触发、单次转换、溢出覆盖
 * （OVR_DATA_OVERWRITTEN）可保证超时读取时拿到最新值而非旧值。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_NOT_SUPPORTED /
 *      HAL_ERROR（Cube 初始化失败），句柄状态同步置 ERROR。 */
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
    case HAL_ADC_RESOLUTION_16BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_16B;
        break;
    case HAL_ADC_RESOLUTION_14BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_14B;
        break;
    case HAL_ADC_RESOLUTION_12BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_12B;
        break;
    case HAL_ADC_RESOLUTION_10BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_10B;
        break;
    case HAL_ADC_RESOLUTION_8BIT:
        hadc->Init.Resolution = ADC_RESOLUTION_8B;
        break;
    default:
        return HAL_NOT_SUPPORTED;
    }
    hadc->Init.DataAlign = (config->alignment == HAL_ADC_ALIGN_LEFT) ?
                           ADC_DATAALIGN_LEFT : ADC_DATAALIGN_RIGHT;
    hadc->Init.ScanConvMode = (config->channel_count > 1U) ?
                              ADC_SCAN_ENABLE : ADC_SCAN_DISABLE;
    hadc->Init.ContinuousConvMode = DISABLE;
    hadc->Init.NbrOfConversion = (config->channel_count == 0U) ?
                                 1U : config->channel_count;
    hadc->Init.DiscontinuousConvMode = DISABLE;
    hadc->Init.NbrOfDiscConversion = 0U;
    hadc->Init.ExternalTrigConv = ADC_SOFTWARE_START;
    hadc->Init.ExternalTrigConvEdge = ADC_EXTERNALTRIGCONVEDGE_NONE;
    hadc->Init.ConversionDataManagement = ADC_CONVERSIONDATA_DR;
    hadc->Init.Overrun = ADC_OVR_DATA_OVERWRITTEN;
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

/* 关闭并复位 ADC，句柄状态回到 RESET 以便再次 init。
 * 只清理 ADC 外设本身，不会恢复 GPIO 的模拟/复用配置，引脚模式由板级负责。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 配置某规则通道的转换顺序（rank）与采样时间。
 * rank 从 1 开始且不超过 16：H7 规则组序列最多 16 个转换，rank 决定结果
 * 在 DMA 缓冲中的下标；sample_time 为 0 时按 64.5 周期处理。
 * 时序约束：须在 ADC 未启动转换时调用，转换过程中改写 SQR/采样寄存器
 * 会导致当前序列不可预期。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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
                                  ADC_SAMPLETIME_64CYCLES_5 :
                                  config->sample_time;
    return ros_cube_status(HAL_ADC_ConfigChannel(hadc, &channel_config));
}

/* 使能 ADC 并按已配置的规则序列启动一次转换（软件触发、非阻塞）。
 * 前提：至少配置过一个 rank 通道，否则启动后不会产生 EOC。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 停止规则组转换并关闭 ADC（不会清除通道配置，可再次 start）。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 单次阻塞采样：把指定通道临时配成 rank1，启动转换后轮询 EOC。
 * timeout 为 HAL 毫秒时基下的轮询上限；超时返回映射错误码且不写 *value，
 * 调用方可据此区分“读到 0”和“没读到”。
 * 无论成功与否都会停止 ADC，避免转换状态残留影响下一次调用。
 * 该函数会覆盖调用者此前配置的 rank 序列，仅适合单通道轮询场景。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_TIMEOUT / HAL_ERROR。 */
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
    channel_config.SamplingTime = ADC_SAMPLETIME_64CYCLES_5;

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

/* 以中断方式启动规则组转换，每次 EOC 触发 ADC 中断。
 * 前提：Cube 工程已把 ADCx_IRQHandler 转发到 HAL_ADC_IRQHandler()，并且
 * 板级已使能对应 NVIC 通道；否则转换完成不会产生回调。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 以 DMA 方式启动规则组转换，结果按 rank 顺序写入 buffer。
 * 前提：DMA 流已在 Cube 层绑定到该 ADC 的请求，且 buffer 容量覆盖全部
 * 转换项；H7 的 ADC DMA 结果固定为 32 位宽，每项占一个 uint32_t。
 * length 按“转换次数”解释（非字节数），上限受 DMA 流的数据项计数限制。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 执行 ADC 偏移自校准。H7 的 ADC 上电后必须校准一次，否则转换结果存在
 * 固定偏差；必须在 ADC 已初始化但尚未启动转换时调用。
 * 本函数只做单端偏移校准（ADC_CALIB_OFFSET），差分输入需改用线性校准。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_adc_calibrate(hal_adc_t *handle)
{
    ADC_HandleTypeDef *hadc;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hadc = (ADC_HandleTypeDef *)handle->base.instance;
    if (hadc == NULL) {
        return HAL_NOT_READY;
    }
    /* H7 提供 ADC 自校准（偏移校准，单端输入）。 */
    return ros_cube_status(HAL_ADCEx_Calibration_Start(
        hadc, ADC_CALIB_OFFSET, ADC_SINGLE_ENDED));
}

/* 返回当前分辨率对应的满量程码值（2^bits - 1），用于把原始码换算成电压。
 * 句柄未就绪返回 0；分辨率字段异常（0 或 >=32，左移会溢出）时返回
 * 0xFFFFFFFF 表示不可用，调用方需自行判定。 */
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


#endif /* ROS_STM32_H7 */
