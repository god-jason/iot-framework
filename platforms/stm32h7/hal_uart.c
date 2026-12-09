/*
 * hal_uart.c - STM32H7 UART HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 USART1/USART2/USART3/UART4/UART5/
 * USART6；hal_uart_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_UART_COUNT   6U

static UART_HandleTypeDef s_huart[STM32_UART_COUNT];

static USART_TypeDef *const s_uart_inst[STM32_UART_COUNT] = {
    [0] = USART1,
#ifdef USART2
    [1] = USART2,
#endif
#ifdef USART3
    [2] = USART3,
#endif
#ifdef UART4
    [3] = UART4,
#endif
#ifdef UART5
    [4] = UART5,
#endif
#ifdef USART6
    [5] = USART6,
#endif
};

/*
 * 取指定编号的静态 UART 句柄并填好 Instance。
 * 参数：instance 0..5 依次对应 USART1..USART6。
 * 返回：句柄指针；编号越界或芯片无该外设时返回 NULL。
 * 注意：每次调用都 memset 句柄，会丢弃此前的配置与回调状态。
 */
static UART_HandleTypeDef *stm32_uart_instance(uint8_t instance)
{
    UART_HandleTypeDef *huart;

    if ((instance >= STM32_UART_COUNT) || (s_uart_inst[instance] == NULL)) {
        return NULL;
    }
    huart = &s_huart[instance];
    memset(huart, 0, sizeof(*huart));
    huart->Instance = s_uart_inst[instance];
    return huart;
}

/* 把公共模式的 TX/RX 组合映射为 Cube 的 UART_MODE_x；未知值按 TX_RX 处理。 */
static uint32_t stm32_uart_mode(hal_uart_mode_e mode)
{
    switch (mode) {
    case HAL_UART_MODE_TX:
        return UART_MODE_TX;
    case HAL_UART_MODE_RX:
        return UART_MODE_RX;
    case HAL_UART_MODE_TX_RX:
    default:
        return UART_MODE_TX_RX;
    }
}

/*
 * 初始化指定编号的 UART。
 * 参数：config - id/波特率/字长/停止位/校验/流控/模式/过采样。
 * 返回：HAL_OK；参数非法（含 id 越界）HAL_INVALID_PARAM；7 位字长
 *       HAL_NOT_SUPPORTED；已初始化 HAL_ALREADY_INIT；Cube 失败 HAL_ERROR。
 * 前提：对应 USARTx 时钟与 GPIO 复用已由板级 MspInit 完成。
 * 注意：H7 只支持 8/9 位数据；过采样 8 时可用波特率上限更低。
 */
int hal_uart_init(hal_uart_t *handle,
                             const hal_uart_config_t *config)
{
    UART_HandleTypeDef *huart;

    if ((handle == NULL) || (config == NULL) || (config->baudrate == 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    huart = stm32_uart_instance(config->id);
    if (huart == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = huart;

    if (config->word_length == HAL_UART_WORD_7BIT) {
        /* STM32H7 只支持 8/9 位数据。 */
        return HAL_NOT_SUPPORTED;
    }

    memset(&huart->Init, 0, sizeof(huart->Init));
    huart->Init.BaudRate = config->baudrate;
    huart->Init.WordLength = (config->word_length == HAL_UART_WORD_9BIT) ?
                             UART_WORDLENGTH_9B : UART_WORDLENGTH_8B;
    huart->Init.StopBits = (config->stop_bits == HAL_UART_STOP_2) ?
                           UART_STOPBITS_2 : UART_STOPBITS_1;
    switch (config->parity) {
    case HAL_UART_PARITY_EVEN:
        huart->Init.Parity = UART_PARITY_EVEN;
        break;
    case HAL_UART_PARITY_ODD:
        huart->Init.Parity = UART_PARITY_ODD;
        break;
    case HAL_UART_PARITY_NONE:
    default:
        huart->Init.Parity = UART_PARITY_NONE;
        break;
    }
    switch (config->flow_control) {
    case HAL_UART_FLOW_RTS:
        huart->Init.HwFlowCtl = UART_HWCONTROL_RTS;
        break;
    case HAL_UART_FLOW_CTS:
        huart->Init.HwFlowCtl = UART_HWCONTROL_CTS;
        break;
    case HAL_UART_FLOW_RTS_CTS:
        huart->Init.HwFlowCtl = UART_HWCONTROL_RTS_CTS;
        break;
    case HAL_UART_FLOW_NONE:
    default:
        huart->Init.HwFlowCtl = UART_HWCONTROL_NONE;
        break;
    }
    huart->Init.Mode = stm32_uart_mode(config->mode);
    huart->Init.OverSampling = config->oversampling ?
                               UART_OVERSAMPLING_16 : UART_OVERSAMPLING_8;

    if (HAL_UART_Init(huart) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 反初始化 UART，状态置 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 说明：不关闭 NVIC 中断，也不释放 GPIO 与时钟；使用中断接收时需自行停止。
 */
int hal_uart_deinit(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart != NULL) {
        (void)HAL_UART_DeInit(huart);
    }

    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 轮询方式发送（阻塞到发送完成或超时）。
 * 返回：HAL_OK；参数非法 HAL_INVALID_PARAM；未初始化 HAL_NOT_READY；
 *       Cube 忙/超时经 ros_cube_status() 转换。
 * 注意：期间忙等，长数据会显著占用 CPU；不能与中断/DMA 发送并发使用同一句柄。
 */
int hal_uart_transmit(hal_uart_t *handle, const uint8_t *data,
                                 size_t length, uint32_t timeout)
{
    UART_HandleTypeDef *huart;
    uint32_t start;
    size_t i;

    if ((handle == NULL) || (data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }
    if (length > 0xFFFFU) {
        return HAL_INVALID_PARAM;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_TX;
    status = HAL_UART_Transmit(huart, (uint8_t *)data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 轮询方式接收：等首字节最多 timeout，之后把已就绪数据尽量取满即返回。
 * 参数：timeout - 毫秒；HAL_TIMEOUT_NONE 表示不等待，HAL_TIMEOUT_FOREVER 一直等。
 * 返回：实际收到的字节数（0 表示超时/无数据），不做错误码区分。
 * 说明：直接读 RDR 寄存器，绕过 HAL 句柄状态机，因此会与中断/DMA 接收冲突，
 *       互斥使用由调用方保证。
 */
int hal_uart_receive(hal_uart_t *handle, uint8_t *data,
                                size_t length, uint32_t timeout)
{
    UART_HandleTypeDef *huart;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return 0;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    /*
     * 一次尽可能多读：轮询 RXNE 等首字节（timeout），之后把已就绪数据
     * 取满即返回；H7 侧没有接收环形缓冲，直接寄存器搬运。
     */
    start = HAL_GetTick();
    for (i = 0U; i < length; i++) {
        while (__HAL_UART_GET_FLAG(huart, UART_FLAG_RXNE) == RESET) {
            if (i > 0U) {
                return (int)i;              /* 已有数据：不再等待 */
            }
            if (timeout == HAL_TIMEOUT_NONE) {
                return 0;
            }
            if (timeout != HAL_TIMEOUT_FOREVER &&
                ((uint32_t)(HAL_GetTick() - start) >= timeout)) {
                return 0;
            }
        }
        data[i] = (uint8_t)(huart->Instance->RDR & 0xFFU);
    }
    return (int)i;
}

/*
 * 中断方式发送（非阻塞）。
 * 返回：HAL_OK 并置 BUSY_TX；参数非法/未初始化/Cube 转换后的状态码。
 * 注意：data 缓冲须在 TX_COMPLETE 回调前保持有效，不能是局部临时缓冲。
 */
int hal_uart_transmit_it(hal_uart_t *handle,
                                    const uint8_t *data, size_t length)
{
    UART_HandleTypeDef *huart;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_UART_Transmit_IT(huart, (uint8_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX;
    }
    return ros_cube_status(status);
}

/*
 * 中断方式接收（非阻塞），收满 length 字节后触发 RX_COMPLETE 回调。
 * 返回：HAL_OK 并置 BUSY_RX；参数非法/未初始化/Cube 转换后的状态码。
 * 注意：data 缓冲须在回调前保持有效；与轮询接收、DMA 接收不可同时使用。
 */
int hal_uart_receive_it(hal_uart_t *handle, uint8_t *data,
                                   size_t length)
{
    UART_HandleTypeDef *huart;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_UART_Receive_IT(huart, data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_RX;
    }
    return ros_cube_status(status);
}

/*
 * DMA 方式发送（非阻塞）。
 * 返回：HAL_OK 并置 BUSY_TX；参数非法/未初始化/Cube 转换后的状态码。
 * 前提：DMA 通道与中断已由板级 Cube MspInit 配置。
 * 注意：H7 若启用 D-Cache，发送缓冲需保证已回写到内存（或放在非缓存区），
 *       否则 DMA 可能读到旧数据；缓冲区在完成回调前不可复用。
 */
int hal_uart_transmit_dma(hal_uart_t *handle,
                                     const uint8_t *data, size_t length)
{
    UART_HandleTypeDef *huart;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_UART_Transmit_DMA(huart, (uint8_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX;
    }
    return ros_cube_status(status);
}

/*
 * DMA 方式接收（非阻塞），收满 length 字节后触发 RX_COMPLETE 回调。
 * 返回：HAL_OK 并置 BUSY_RX；参数非法/未初始化/Cube 转换后的状态码。
 * 注意：H7 启用 D-Cache 时，读取接收缓冲前需无效化对应 cache 行，否则可能
 *       读到旧数据；缓冲须在回调前保持有效。
 */
int hal_uart_receive_dma(hal_uart_t *handle, uint8_t *data,
                                    size_t length)
{
    UART_HandleTypeDef *huart;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_UART_Receive_DMA(huart, data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_RX;
    }
    return ros_cube_status(status);
}

/*
 * 空闲中断接收：本平台不支持。
 * 返回：恒为 HAL_NOT_SUPPORTED（H7 Cube HAL 没有 ReceiveToIdle 接口）。
 * 说明：参数仅为统一接口保留，全部忽略。
 */
int hal_uart_receive_to_idle(hal_uart_t *handle,
                                        uint8_t *data, size_t length,
                                        hal_transfer_mode_e mode)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(mode);
    /* STM32H7 的 Cube HAL 不提供 HAL_UARTEx_ReceiveToIdle_DMA。 */
    return HAL_NOT_SUPPORTED;
}

/*
 * 查询中断/DMA 接收已完成的字节数（RxXferSize - RxXferCount）。
 * 返回：已收字节数；句柄无效或当前不在接收态返回 0。
 */
size_t hal_uart_get_rx_count(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0U;
    }
    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart->RxState == HAL_UART_STATE_BUSY_RX) {
        return (size_t)(huart->RxXferSize - huart->RxXferCount);
    }
    return 0U;
}

/*
 * 中止中断/DMA 发送，状态回到 READY。
 * 返回：HAL_NOT_READY（句柄为空或未初始化）或 Cube 状态转换值。
 */
int hal_uart_abort_tx(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_UART_AbortTransmit(huart));
}

/*
 * 中止中断/DMA 接收，状态回到 READY。
 * 返回：HAL_NOT_READY 或 Cube 状态转换值。
 * 注意：会关闭句柄的接收状态机，若仍需接收须重新调用 receive_it/receive_dma。
 */
int hal_uart_abort_rx(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_UART_AbortReceive(huart));
}

/* 中止全部收发（发送与接收），状态回到 READY。返回 HAL_NOT_READY / Cube 状态。 */
int hal_uart_abort(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    huart = (UART_HandleTypeDef *)handle->base.instance;
    if (huart == NULL) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_UART_Abort(huart));
}

/* 返回 HAL 层状态；handle 为 NULL 时按 RESET 处理。 */
hal_state_e hal_uart_get_state(hal_uart_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}

/* 返回缓存的错误码；handle 为 NULL 时返回 HAL_INVALID_PARAM。 */
int hal_uart_get_error(hal_uart_t *handle)
{
    return (handle != NULL) ? handle->base.error : HAL_INVALID_PARAM;
}

/*
 * 注册 PORT 层事件回调（发送/接收完成、错误）。
 * 参数：callback - 回调函数，可为 NULL（仅取消回调）；user_data - 透传指针。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 说明：回调在中断上下文执行，必须短小且不可阻塞。
 */
int hal_uart_register_callback(hal_uart_t *handle,
                                          hal_uart_callback_t callback,
                                          void *user_data)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->callback = callback;
    handle->user_data = user_data;
    return HAL_OK;
}

/*
 * 供 USARTx_IRQHandler() 调用。用户工程的中断服务函数应替换为：
 *   void USART1_IRQHandler(void) { ros_stm32_uart_irq_handler(&huart1_port); }
 * 本函数内部调用 HAL_UART_IRQHandler()，然后按状态派发 PORT 回调。
 */
void ros_stm32_uart_irq_handler(hal_uart_t *handle)
{
    UART_HandleTypeDef *huart;
    hal_state_e previous;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return;
    }

    huart = (UART_HandleTypeDef *)handle->base.instance;
    previous = handle->base.state;

    HAL_UART_IRQHandler(huart);

    if ((previous == HAL_STATE_BUSY_TX) &&
        (huart->gState == HAL_UART_STATE_READY)) {
        handle->base.state = HAL_STATE_READY;
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_UART_EVENT_TX_COMPLETE,
                             (size_t)huart->TxXferSize, handle->user_data);
        }
    }

    if ((previous == HAL_STATE_BUSY_RX) &&
        (huart->RxState == HAL_UART_STATE_READY)) {
        handle->base.state = HAL_STATE_READY;
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_UART_EVENT_RX_COMPLETE,
                             (size_t)huart->RxXferSize, handle->user_data);
        }
    }

    if (huart->ErrorCode != HAL_UART_ERROR_NONE) {
        handle->base.error = HAL_ERROR;
        handle->base.state = HAL_STATE_ERROR;
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_UART_EVENT_ERROR, 0U,
                             handle->user_data);
        }
        huart->ErrorCode = HAL_UART_ERROR_NONE;
    }
}


#endif /* ROS_STM32_H7 */
