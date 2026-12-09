/*
 * hal_can.c - STM32F4 CAN HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_CAN_MAX_FILTER_BANK 27U

/*
 * 把工作模式枚举映射为 CAN_MODE_x。
 * 说明：Loopback 用于自测（发送不外发，只回环到自身接收）；
 *       Silent 只收不发（可用于总线监听）；Silent_Loopback 两者叠加。
 */
static uint32_t stm32_can_mode(hal_can_mode_e mode)
{
    switch (mode) {
    case HAL_CAN_MODE_LOOPBACK:
        return CAN_MODE_LOOPBACK;
    case HAL_CAN_MODE_SILENT:
        return CAN_MODE_SILENT;
    case HAL_CAN_MODE_SILENT_LOOPBACK:
        return CAN_MODE_SILENT_LOOPBACK;
    case HAL_CAN_MODE_NORMAL:
    default:
        return CAN_MODE_NORMAL;
    }
}

/*
 * 由波特率反算位时序参数（Prescaler / BS1 / BS2 / SJW）。
 * 参数：bitrate 为期望波特率，0 时按 500kbps 处理；输出为寄存器编码值。
 * 说明：先算出一个位时间包含的 APB1 时钟数 pclk/bitrate，再选最小的
 *       预分频使每段时间片 tq 数不超过 25（BS1+BS2+1 <= 25），
 *       BS2 固定 2 个 tq、SJW 固定 1 个 tq，故采样点约在 (1+BS1)/(1+BS1+2)。
 * 注意：这里只做整除近似，不满足 CAN 位时序对采样点（一般 75%~87.5%）
 *       与时钟容差的要求，长总线或高波特率下需按器件手册精算。
 */
static void stm32_can_timing(uint32_t bitrate, uint32_t *prescaler,
                          uint32_t *bs1, uint32_t *bs2, uint32_t *sjw)
{
    uint32_t pclk = HAL_RCC_GetPCLK1Freq();
    uint32_t tq_total;
    uint32_t presc = 1U;
    uint32_t tqs;

    if (bitrate == 0U) {
        bitrate = 500000U;
    }
    tq_total = pclk / bitrate;
    if (tq_total < 4U) {
        tq_total = 4U;
    }

    while (((tq_total / presc) > 25U) && (presc < 1024U)) {
        presc++;
    }

    tqs = tq_total / presc;
    if (tqs < 4U) {
        tqs = 4U;
    }
    if (tqs > 25U) {
        tqs = 25U;
    }

    *prescaler = presc;
    *bs1 = (tqs > 3U) ? (tqs - 3U) : 1U;
    *bs2 = 2U;
    *sjw = 1U;
}

/*
 * 把平台帧结构转换成 Cube 的发送头。
 * 参数：frame->id 在标准帧下取低 11 位，扩展帧下取低 29 位；
 *       frame_type 决定 RTR（远程帧不带数据）。
 * 说明：DLC 直接透传（0..8），未做范围检查，调用方需保证不超 8；
 *       关闭全局时间戳，避免额外的时间标记字段干扰数据长度。
 */
static void stm32_can_frame_to_header(const hal_can_frame_t *frame,
                                   CAN_TxHeaderTypeDef *header)
{
    memset(header, 0, sizeof(*header));
    if (frame->id_type == HAL_CAN_ID_EXTENDED) {
        header->ExtId = frame->id & 0x1FFFFFFFU;
        header->IDE = CAN_ID_EXT;
    } else {
        header->StdId = frame->id & 0x7FFU;
        header->IDE = CAN_ID_STD;
    }
    header->RTR = (frame->frame_type == HAL_CAN_FRAME_REMOTE) ?
                  CAN_RTR_REMOTE : CAN_RTR_DATA;
    header->DLC = frame->dlc;
    header->TransmitGlobalTime = DISABLE;
}

static uint32_t *stm32_can_filter_bank(const hal_can_t *handle);

/*
 * 初始化一路 CAN（仅经典 CAN，不支持 CAN FD）。
 * 参数：config->bitrate 决定位时序；mode 决定正常/回环/静默。
 * 返回：HAL_OK；enable_fd 为真返回 HAL_NOT_SUPPORTED（F4 无 FD 控制器）；
 *       已初始化返回 HAL_ALREADY_INIT；Cube 初始化失败返回 HAL_ERROR。
 * 前提：需先使能 CANx 时钟，并把 TX/RX 引脚配成 AF9；外部需 120Ω 终端电阻。
 * 配置：开启自动离线恢复、自动唤醒、自动重传；接收 FIFO0 不加锁（新报文
 *       可覆盖最旧报文）；关闭发送优先级按 ID 排序。
 * 中断：使能 FIFO0 消息挂起/发送邮箱空/错误三类中断，需用户实现
 *       CANx_RX0/TX/SCE 中断并调用 ros_stm32_can_irq_handler。
 */
int hal_can_init(hal_can_t *handle,
                            const hal_can_config_t *config)
{
    CAN_HandleTypeDef *hcan;
    uint32_t prescaler;
    uint32_t bs1;
    uint32_t bs2;
    uint32_t sjw;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (config->enable_fd) {
        return HAL_NOT_SUPPORTED;
    }

    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if ((hcan == NULL) || (hcan->Instance == NULL)) {
        return HAL_NOT_READY;
    }

    stm32_can_timing(config->bitrate, &prescaler, &bs1, &bs2, &sjw);

    memset(&hcan->Init, 0, sizeof(hcan->Init));
    hcan->Init.Prescaler = prescaler;
    hcan->Init.Mode = stm32_can_mode(config->mode);
    hcan->Init.SyncJumpWidth = sjw;
    hcan->Init.TimeSeg1 = bs1;
    hcan->Init.TimeSeg2 = bs2;
    hcan->Init.TimeTriggeredMode = DISABLE;
    hcan->Init.AutoBusOff = ENABLE;
    hcan->Init.AutoWakeUp = ENABLE;
    hcan->Init.AutoRetransmission = ENABLE;
    hcan->Init.ReceiveFifoLocked = DISABLE;
    hcan->Init.TransmitFifoPriority = DISABLE;

    if (HAL_CAN_Init(hcan) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    {
        uint32_t *bank_ptr = stm32_can_filter_bank(handle);

        if (bank_ptr != NULL) {
            *bank_ptr = 0U;
        }
    }

    (void)HAL_CAN_ActivateNotification(
        hcan, CAN_IT_RX_FIFO0_MSG_PENDING | CAN_IT_TX_MAILBOX_EMPTY |
              CAN_IT_ERROR);
    return HAL_OK;
}

/*
 * 关闭 CAN 并把状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：DeInit 会退出初始化模式并使 CAN 脱离总线，不会自动通知对端。
 */
int hal_can_deinit(hal_can_t *handle)
{
    CAN_HandleTypeDef *hcan;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan != NULL) {
        (void)HAL_CAN_Stop(hcan);
        (void)HAL_CAN_DeInit(hcan);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 启动 CAN（清除 INRQ，进入正常通信状态）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 说明：启动后需等待 11 个隐性位才能参与总线仲裁（硬件自动完成）。
 */
int hal_can_start(hal_can_t *handle)
{
    CAN_HandleTypeDef *hcan;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_CAN_Start(hcan));
}

/*
 * 停止 CAN（置 INRQ 进入初始化/离线状态）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 */
int hal_can_stop(hal_can_t *handle)
{
    CAN_HandleTypeDef *hcan;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_CAN_Stop(hcan));
}

/*
 * 阻塞发送一帧经典 CAN 报文。
 * 参数：frame->dlc <= 8 且 fd 必须为 false；timeout 语义为：HAL_TIMEOUT_NONE
 *       立即返回、HAL_TIMEOUT_FOREVER 死等、其它值按毫秒计时。
 * 返回：HAL_OK；超时返回 HAL_TIMEOUT；不支持 FD 或 DLC>8 返回
 *       HAL_NOT_SUPPORTED。
 * 说明：Cube 的发送邮箱是硬件 FIFO，报文一旦进入邮箱即视为发送成功，
 *       数据已被复制，返回后调用者的缓冲区可立即复用；实际总线仲裁与
 *       ACK 由硬件完成，失败会体现在错误中断中。
 */
int hal_can_transmit(hal_can_t *handle,
                                const hal_can_frame_t *frame,
                                uint32_t timeout)
{
    CAN_HandleTypeDef *hcan;
    CAN_TxHeaderTypeDef header;
    uint32_t mailbox;
    uint32_t start_tick;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (frame == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if ((frame->fd) || (frame->dlc > 8U)) {
        return HAL_NOT_SUPPORTED;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }

    stm32_can_frame_to_header(frame, &header);
    start_tick = HAL_GetTick();

    for (;;) {
        status = HAL_CAN_AddTxMessage(hcan, &header,
                                      (uint8_t *)frame->data, &mailbox);
        if (status == HAL_OK) {
            return HAL_OK;
        }
        if (timeout == HAL_TIMEOUT_NONE) {
            return HAL_TIMEOUT;
        }
        if ((timeout != HAL_TIMEOUT_FOREVER) &&
            ((HAL_GetTick() - start_tick) >= timeout)) {
            return HAL_TIMEOUT;
        }
    }
}

/*
 * 阻塞接收一帧报文（固定从 FIFO0 取）。
 * 参数：timeout 语义同 hal_can_transmit。
 * 返回：HAL_OK 并填好 frame；无报文返回 HAL_TIMEOUT；读取失败返回 HAL_ERROR。
 * 说明：先查 FIFO 填充级别再读，避免 HAL 在空 FIFO 上阻塞；
 *       FIFO 深度为 3，溢出时按初始化配置会覆盖最旧报文。
 */
int hal_can_receive(hal_can_t *handle,
                               hal_can_frame_t *frame, uint32_t timeout)
{
    CAN_HandleTypeDef *hcan;
    CAN_RxHeaderTypeDef header;
    uint32_t start_tick;

    if ((handle == NULL) || (frame == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }

    start_tick = HAL_GetTick();

    for (;;) {
        if (HAL_CAN_GetRxFifoFillLevel(hcan, CAN_RX_FIFO0) > 0U) {
            memset(frame, 0, sizeof(*frame));
            if (HAL_CAN_GetRxMessage(hcan, CAN_RX_FIFO0, &header,
                                     frame->data) != HAL_OK) {
                return HAL_ERROR;
            }
            frame->id = (header.IDE == CAN_ID_EXT) ?
                        header.ExtId : header.StdId;
            frame->id_type = (header.IDE == CAN_ID_EXT) ?
                             HAL_CAN_ID_EXTENDED : HAL_CAN_ID_STANDARD;
            frame->frame_type = (header.RTR == CAN_RTR_REMOTE) ?
                                HAL_CAN_FRAME_REMOTE : HAL_CAN_FRAME_DATA;
            frame->dlc = (uint8_t)header.DLC;
            frame->fd = false;
            frame->brs = false;
            return HAL_OK;
        }

        if (timeout == HAL_TIMEOUT_NONE) {
            return HAL_TIMEOUT;
        }
        if ((timeout != HAL_TIMEOUT_FOREVER) &&
            ((HAL_GetTick() - start_tick) >= timeout)) {
            return HAL_TIMEOUT;
        }
    }
}

/*
 * 以中断方式提交一帧发送请求（立即返回，不等待邮箱）。
 * 返回：Cube 状态映射后的结果；不支持 FD 或 DLC>8 返回 HAL_NOT_SUPPORTED。
 * 注意：邮箱满时 Cube 返回 HAL_BUSY；发送完成事件由
 *       ros_stm32_can_irq_handler 派发 HAL_EVENT_TX_COMPLETE。
 */
int hal_can_transmit_it(hal_can_t *handle,
                                   const hal_can_frame_t *frame)
{
    CAN_HandleTypeDef *hcan;
    CAN_TxHeaderTypeDef header;
    uint32_t mailbox;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (frame == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if ((frame->fd) || (frame->dlc > 8U)) {
        return HAL_NOT_SUPPORTED;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }

    stm32_can_frame_to_header(frame, &header);
    status = HAL_CAN_AddTxMessage(hcan, &header, (uint8_t *)frame->data,
                                  &mailbox);
    return ros_cube_status(status);
}

#define STM32_CAN_FILTER_OWNERS 2U

static struct {
    const hal_can_t *owner;
    uint32_t bank;
} s_can_filter_owners[STM32_CAN_FILTER_OWNERS];

/*
 * 取得该 handle 对应的“下一个可用过滤器组”编号指针。
 * 返回：指向 bank 计数的指针；没有空闲槽位时返回 NULL。
 * 说明：F4 最多 28 个过滤器组（0..27），本适配按 handle 线性分配，
 *       最多记录 STM32_CAN_FILTER_OWNERS 个实例；指针内容由
 *       hal_can_add_filter 递增，实现“每次添加用新组”。
 */
static uint32_t *stm32_can_filter_bank(const hal_can_t *handle)
{
    uint32_t i;

    for (i = 0U; i < STM32_CAN_FILTER_OWNERS; i++) {
        if (s_can_filter_owners[i].owner == handle) {
            return &s_can_filter_owners[i].bank;
        }
    }
    for (i = 0U; i < STM32_CAN_FILTER_OWNERS; i++) {
        if (s_can_filter_owners[i].owner == NULL) {
            s_can_filter_owners[i].owner = handle;
            s_can_filter_owners[i].bank = 0U;
            return &s_can_filter_owners[i].bank;
        }
    }
    return NULL;
}

/*
 * 添加一个 32 位掩码模式的接收过滤器，并分配到 FIFO0。
 * 参数：filter->id 为期望 ID，filter->mask 为掩码（1 表示该位必须匹配）。
 * 返回：HAL_OK；过滤器组耗尽返回 HAL_NO_MEMORY；Cube 配置失败返回映射错误。
 * 位布局：32 位过滤器寄存器的内容为 STDID[31:21] | IDE | EXID | RTR，
 *         因此标准帧把 11 位 ID 左移 5 位，扩展帧把 29 位 ID 拆成
 *         “高 16 位取 ID>>13、低 16 位取 (ID<<3)&0xFFFF”，掩码同理。
 * 说明：只配置本组，不改动其它组；SlaveStartFilterBank=14 适用于双 CAN
 *       器件（第二路 CAN 从第 14 组开始）。
 */
int hal_can_add_filter(hal_can_t *handle,
                                  const hal_can_filter_t *filter)
{
    CAN_HandleTypeDef *hcan;
    CAN_FilterTypeDef config;
    uint32_t bank;
    uint32_t *bank_ptr;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (filter == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }

    bank_ptr = stm32_can_filter_bank(handle);
    if (bank_ptr == NULL) {
        return HAL_NO_MEMORY;
    }
    bank = *bank_ptr;
    if (bank > STM32_CAN_MAX_FILTER_BANK) {
        return HAL_NO_MEMORY;
    }

    memset(&config, 0, sizeof(config));
    config.FilterBank = bank;
    config.FilterMode = CAN_FILTERMODE_IDMASK;
    config.FilterScale = CAN_FILTERSCALE_32BIT;
    config.FilterFIFOAssignment = CAN_FILTER_FIFO0;
    config.FilterActivation = CAN_FILTER_ENABLE;
    config.SlaveStartFilterBank = 14U;

    if (filter->id_type == HAL_CAN_ID_EXTENDED) {
        config.FilterIdHigh = (uint16_t)(filter->id >> 13);
        config.FilterIdLow = (uint16_t)((filter->id << 3) & 0xFFFFU);
        config.FilterMaskIdHigh = (uint16_t)(filter->mask >> 13);
        config.FilterMaskIdLow = (uint16_t)((filter->mask << 3) & 0xFFFFU);
    } else {
        config.FilterIdHigh = (uint16_t)((filter->id << 5) & 0xFFFFU);
        config.FilterIdLow = 0U;
        config.FilterMaskIdHigh = (uint16_t)((filter->mask << 5) & 0xFFFFU);
        config.FilterMaskIdLow = 0U;
    }

    status = HAL_CAN_ConfigFilter(hcan, &config);
    if (status == HAL_OK) {
        *bank_ptr = bank + 1U;
    }
    return ros_cube_status(status);
}

/*
 * 关闭全部过滤器组（0..27），并把分配计数清零。
 * 返回：HAL_OK；未初始化返回 HAL_NOT_READY。
 * 注意：过滤器全部关闭后，FIFO0 将收不到任何报文（不会退化成全通模式），
 *       需要重新添加至少一个过滤器。
 */
int hal_can_clear_filters(hal_can_t *handle)
{
    CAN_HandleTypeDef *hcan;
    CAN_FilterTypeDef config;
    uint32_t bank;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    if (hcan == NULL) {
        return HAL_NOT_READY;
    }

    for (bank = 0U; bank <= STM32_CAN_MAX_FILTER_BANK; bank++) {
        memset(&config, 0, sizeof(config));
        config.FilterBank = bank;
        config.FilterActivation = CAN_FILTER_DISABLE;
        (void)HAL_CAN_ConfigFilter(hcan, &config);
    }
    {
        uint32_t *bank_ptr = stm32_can_filter_bank(handle);

        if (bank_ptr != NULL) {
            *bank_ptr = 0U;
        }
    }
    return HAL_OK;
}

/*
 * CAN 中断统一入口，供 CANx_RX0/TX/SCE 中断服务函数调用。
 * 返回：无。
 * 实现：先交给 HAL_CAN_IRQHandler 清标志并驱动内部状态机，再按
 *       ErrorCode → FIFO0 非空 → 有空闲发送邮箱 的优先级派发事件。
 * 约束：回调运行在中断上下文，禁止阻塞；错误事件派发后清空 ErrorCode，
 *       避免同一次错误被重复上报。
 */
void ros_stm32_can_irq_handler(hal_can_t *handle)
{
    CAN_HandleTypeDef *hcan;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return;
    }
    hcan = (CAN_HandleTypeDef *)handle->base.instance;
    HAL_CAN_IRQHandler(hcan);

    if (hcan->ErrorCode != HAL_CAN_ERROR_NONE) {
        handle->base.error = HAL_ERROR;
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_EVENT_ERROR, handle->user_data);
        }
        hcan->ErrorCode = HAL_CAN_ERROR_NONE;
    } else if (HAL_CAN_GetRxFifoFillLevel(hcan, CAN_RX_FIFO0) > 0U) {
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_EVENT_RX_COMPLETE,
                             handle->user_data);
        }
    } else if (HAL_CAN_GetTxMailboxesFreeLevel(hcan) > 0U) {
        if (handle->callback != NULL) {
            handle->callback(handle, HAL_EVENT_TX_COMPLETE,
                             handle->user_data);
        }
    }
}


#endif /* ROS_STM32_F4 */
