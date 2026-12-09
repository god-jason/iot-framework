/*
 * hal_dma.c - STM32H7 DMA HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 把公共数据宽度映射为 DMA 的 MEMORY_DATA_SIZE_x 编码。
 * 该编码同时用于外设侧和对齐字段（数值相同、含义不同），因此一个函数
 * 即可复用于 MemDataAlignment / PeriphDataAlignment；默认按字节处理。 */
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

/* 把公共优先级映射为 DMA_PRIORITY_x：H7 每个流有 4 级硬件仲裁优先级，
 * 多流争用同一 AHB 端口时高优先级先获得总线，低优先级可能被长期压制。 */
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

/* 初始化 DMA 流/通道：方向、地址自增、数据宽度、循环模式、优先级与请求号。
 * 前提：句柄（含 Instance）由板级填入，且对应 DMA 控制器时钟已使能。
 * 方向与自增的对应关系：M2P 时“源=内存、目的=外设”，P2M 时相反，
 * 因此 PeriphDataAlignment / MemDataAlignment 需按方向交换宽度来源；
 * 否则会出现按字搬运字节的错误。
 * H7 用 DMAMUX 的 Request 号选择外设请求（F4 的 Channel 字段已改为 Request），
 * 须与所用外设的 DMAMUX 请求编号一致，且在 HAL_DMA_Init() 前设置。
 * 未使用的 Burst/MemBurst 等字段由 memset 置 0，即单次传输、无 FIFO 突发。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_NOT_READY / HAL_ERROR。 */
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
    /* H7 通过 DMAMUX 选择请求号；F4 的通道号字段在 H7 已改为 Request。 */
    hdma->Init.Request = config->request;

    if (HAL_DMA_Init(hdma) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 停用并复位 DMA 流：关闭流使能、清中断标志，之后可重新 init。
 * 若流仍在搬运，DeInit 会立即中止，目标缓冲区内容可能不完整。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 启动一次 DMA 传输（源地址、目的地址、传输项数）。
 * 地址以 uintptr_t 传入，H7 的地址空间为 32 位，内部按 32 位截断是安全的。
 * 限制：仅支持内存到内存（M2M）。外设方向必须知道具体流与请求的对应关系，
 * 公共 API 的 request 字段不足以安全推导，故直接返回 HAL_NOT_SUPPORTED，
 * 避免把数据搬到错误外设上。M2M 在 H7 上只能由 DMA1/DMA2 的流发起，
 * BDMA 不支持该模式。
 * 传输期间状态置 BUSY，完成后需由调用方轮询计数或等待完成中断再改状态。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_NOT_SUPPORTED /
 *      ros_cube_status() 映射码。 */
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

/* 中止当前传输并回到 READY。HAL_DMA_Abort 会关闭流并等待其真正停止，
 * 在中断上下文中可能因等待硬件而耗时，建议仅在任务上下文调用。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 暂停传输：H7 的 DMA 流没有独立的挂起位，只能中止后重新配置，
 * 无法无损恢复，故不实现，恒返回 HAL_NOT_SUPPORTED。 */
int hal_dma_suspend(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/* 恢复传输：与 suspend 对称，硬件无挂起状态可恢复，恒返回
 * HAL_NOT_SUPPORTED；需要续传应重新调用 hal_dma_start()。 */
int hal_dma_resume(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/* 返回剩余未传输项数（NDTR 寄存器值），可用于计算进度或判断是否完成。
 * 句柄或实例无效时返回 0；循环模式下该值会随回绕反复变化，不能当作
 * “总进度”使用。 */
size_t hal_dma_get_remaining(hal_dma_t *handle)
{
    DMA_HandleTypeDef *hdma;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0U;
    }
    hdma = (DMA_HandleTypeDef *)handle->base.instance;
    return (size_t)__HAL_DMA_GET_COUNTER(hdma);
}


#endif /* ROS_STM32_H7 */
