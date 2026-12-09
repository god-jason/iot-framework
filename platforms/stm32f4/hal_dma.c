/*
 * hal_dma.c - STM32F4 DMA HAL 适配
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
 * 把平台数据宽度映射为 DMA 的存储/外设对齐枚举。
 * 说明：DMA_PDATAALIGN_x 与 DMA_MDATAALIGN_x 在 Cube 中数值相同，
 *       这里统一返回存储侧枚举，赋值给任一字段都等价；
 *       宽度不匹配会导致打包/拆包，传输项数按最窄宽度计算。
 */
static uint32_t stm32_dma_width(hal_dma_width_e width)
{
    switch (width) {
    case HAL_DMA_WIDTH_16BIT:
        return DMA_MEMORY_DATA_SIZE_HALFWORD;
    case HAL_DMA_WIDTH_32BIT:
        return DMA_MEMORY_DATA_SIZE_WORD;
    case HAL_DMA_WIDTH_8BIT:
    default:
        return DMA_MEMORY_DATA_SIZE_BYTE;
    }
}

/*
 * 把优先级枚举映射为 DMA_PRIORITY_x。
 * 说明：优先级只在多个流同时请求同一 AHB 总线时仲裁，不是抢占中断；
 *       高优先级流会推迟低优先级流的传输，但不改变其数据正确性。
 */
static uint32_t stm32_dma_priority(hal_dma_priority_e priority)
{
    switch (priority) {
    case HAL_DMA_PRIORITY_MEDIUM:
        return DMA_PRIORITY_MEDIUM;
    case HAL_DMA_PRIORITY_HIGH:
        return DMA_PRIORITY_HIGH;
    case HAL_DMA_PRIORITY_VERY_HIGH:
        return DMA_PRIORITY_VERY_HIGH;
    case HAL_DMA_PRIORITY_LOW:
    default:
        return DMA_PRIORITY_LOW;
    }
}

/*
 * 初始化一个 DMA 流。
 * 参数：direction 决定源/目的方向；src_width/dst_width 分别描述“源侧/目的侧”
 *       的数据宽度；src_increment/dst_increment 控制地址自增；mode 为单次/循环。
 * 返回：HAL_OK；方向非法返回 HAL_INVALID_PARAM；句柄未填 Instance 或
 *       Cube 初始化失败返回 HAL_NOT_READY / HAL_ERROR。
 * 前提：handle->base.instance 必须指向已填好 Instance（DMAx_Streamy）的句柄，
 *       且 DMA 控制器时钟已使能；外设请求号（Channel/Sel）需由用户在此前配置。
 * 约束：内存到内存模式只有 DMA2 支持；循环模式会持续重装 NDTR，需软件停止。
 */
int hal_dma_init(hal_dma_t *handle,
                            const hal_dma_config_t *config)
{
    DMA_HandleTypeDef *hdma;
    uint32_t periph_width;
    uint32_t mem_width;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    if ((hdma == NULL) || (hdma->Instance == NULL)) {
        return HAL_NOT_READY;
    }

    memset(&hdma->Init, 0, sizeof(hdma->Init));

    switch (config->direction) {
    case HAL_DMA_MEMORY_TO_MEMORY:
        hdma->Init.Direction = DMA_MEMORY_TO_MEMORY;
        break;
    case HAL_DMA_MEMORY_TO_PERIPH:
        hdma->Init.Direction = DMA_MEMORY_TO_PERIPH;
        break;
    case HAL_DMA_PERIPH_TO_MEMORY:
        hdma->Init.Direction = DMA_PERIPH_TO_MEMORY;
        break;
    default:
        return HAL_INVALID_PARAM;
    }

    periph_width = stm32_dma_width(config->src_width);
    mem_width = stm32_dma_width(config->dst_width);

    if (config->direction == HAL_DMA_MEMORY_TO_PERIPH) {
        hdma->Init.PeriphInc = config->dst_increment ?
                               DMA_PINC_ENABLE : DMA_PINC_DISABLE;
        hdma->Init.MemInc = config->src_increment ?
                            DMA_MINC_ENABLE : DMA_MINC_DISABLE;
        hdma->Init.PeriphDataAlignment = mem_width;
        hdma->Init.MemDataAlignment = periph_width;
    } else if (config->direction == HAL_DMA_PERIPH_TO_MEMORY) {
        hdma->Init.PeriphInc = config->src_increment ?
                               DMA_PINC_ENABLE : DMA_PINC_DISABLE;
        hdma->Init.MemInc = config->dst_increment ?
                            DMA_MINC_ENABLE : DMA_MINC_DISABLE;
        hdma->Init.PeriphDataAlignment = periph_width;
        hdma->Init.MemDataAlignment = mem_width;
    } else {
        hdma->Init.PeriphInc = config->src_increment ?
                               DMA_PINC_ENABLE : DMA_PINC_DISABLE;
        hdma->Init.MemInc = config->dst_increment ?
                            DMA_MINC_ENABLE : DMA_MINC_DISABLE;
        hdma->Init.PeriphDataAlignment = periph_width;
        hdma->Init.MemDataAlignment = mem_width;
    }

    hdma->Init.Mode = (config->mode == HAL_DMA_MODE_CIRCULAR) ?
                      DMA_CIRCULAR : DMA_NORMAL;
    hdma->Init.Priority = stm32_dma_priority(config->priority);

    if (HAL_DMA_Init(hdma) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 关闭 DMA 流并把状态复位。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：若传输正在进行，DeInit 会关闭流并使能位清零，不会等待当前项完成。
 */
int hal_dma_deinit(hal_dma_t *handle)
{
    DMA_HandleTypeDef *hdma;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }

    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    if (hdma != NULL) {
        (void)HAL_DMA_DeInit(hdma);
    }

    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 启动一次 DMA 传输。
 * 参数：src/dst 为源/目的地址，length 为传输项数（按 Init 中配置的宽度解释）。
 * 返回：HAL_OK；参数非法返回 HAL_INVALID_PARAM；非内存到内存方向返回
 *       HAL_NOT_SUPPORTED；启动失败返回 Cube 状态映射值。
 * 约束：只支持 MEMORY_TO_MEMORY；外设方向需要具体的 DMA 请求号，
 *       公共 API 无法安全推导，故由具体外设驱动自行调用 HAL_DMA_Start_IT。
 * 状态：启动后置 BUSY，本适配无完成回调，需调用 hal_dma_stop 或
 *       在 DMA 中断里自行恢复。
 */
int hal_dma_start(hal_dma_t *handle, uintptr_t src,
                             uintptr_t dst, size_t length)
{
    DMA_HandleTypeDef *hdma;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (length == 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    /*
     * 外设方向需要具体的 DMA 请求号/通道映射，公共 API 无法从 request
     * 字段安全推导，返回 NOT_SUPPORTED。M2M 可直接启动。
     */
    if (handle->config.direction != HAL_DMA_MEMORY_TO_MEMORY) {
        return HAL_NOT_SUPPORTED;
    }

    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    if (hdma == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY;
    status = HAL_DMA_Start(hdma, (uint32_t)src, (uint32_t)dst,
                           (uint32_t)length);
    if (status != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return ros_cube_status(status);
    }
    return HAL_OK;
}

/*
 * 中止当前 DMA 传输。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 注意：Abort 会关闭流并等待 EN 位清零（F4 需若干 AHB 周期），
 *       在极高频率中断中调用可能阻塞。
 */
int hal_dma_stop(hal_dma_t *handle)
{
    DMA_HandleTypeDef *hdma;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }

    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    if (hdma == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_DMA_Abort(hdma);
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(status);
}

/*
 * 暂停 DMA 传输（占位）。
 * 返回：恒为 HAL_NOT_SUPPORTED。
 * 说明：F4 的 DMA 流没有硬件暂停位，只能 Abort 后重新配置，
 *       无法保证“暂停再续传”的数据连续性。
 */
int hal_dma_suspend(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * 恢复 DMA 传输（占位）。
 * 返回：恒为 HAL_NOT_SUPPORTED；原因同 hal_dma_suspend。
 */
int hal_dma_resume(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * 查询剩余待传输项数（读 NDTR）。
 * 返回：剩余项数；句柄无效返回 0。
 * 说明：若传输已关闭，NDTR 保持上次写入值，不能据此判断传输完成；
 *       循环模式下 NDTR 会周期性重装。
 */
size_t hal_dma_get_remaining(hal_dma_t *handle)
{
    DMA_HandleTypeDef *hdma;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0U;
    }
    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    return (size_t)__HAL_DMA_GET_COUNTER(hdma);
}


#endif /* ROS_STM32_F4 */
