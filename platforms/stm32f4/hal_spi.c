/*
 * hal_spi.c - STM32F4 SPI HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 SPI1..SPI6；
 * hal_spi_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_SPI_COUNT    6U

static SPI_HandleTypeDef s_hspi[STM32_SPI_COUNT];

static SPI_TypeDef *const s_spi_inst[STM32_SPI_COUNT] = {
    [0] = SPI1,
#ifdef SPI2
    [1] = SPI2,
#endif
#ifdef SPI3
    [2] = SPI3,
#endif
#ifdef SPI4
    [3] = SPI4,
#endif
#ifdef SPI5
    [4] = SPI5,
#endif
#ifdef SPI6
    [5] = SPI6,
#endif
};

/*
 * 取指定编号的 SPI 静态句柄并填好 Instance。
 * 参数：instance 为 0..5，依次对应 SPI1..SPI6。
 * 返回：句柄指针；编号越界或该 SPI 在芯片上不存在时返回 NULL。
 * 注意：每次调用都会 memset 句柄，会丢掉此前的 Init（含分频）配置。
 */
static SPI_HandleTypeDef *stm32_spi_instance(uint8_t instance)
{
    SPI_HandleTypeDef *hspi;

    if ((instance >= STM32_SPI_COUNT) || (s_spi_inst[instance] == NULL)) {
        return NULL;
    }
    hspi = &s_hspi[instance];
    memset(hspi, 0, sizeof(*hspi));
    hspi->Instance = s_spi_inst[instance];
    return hspi;
}

/*
 * 由目标波特率选最小可满足的 2 的幂次分频（2..256）。
 * 参数：baudrate 为期望 SCK 频率，0 时按最大速率（分频 2）处理。
 * 返回：SPI_BAUDRATEPRESCALER_x。
 * 说明：先算 divider = ceil(pclk/baudrate)，再向上取到硬件支持的档位，
 *       因此实际速率只会 <= 期望值；分频不足 2 或超 256 时取边界档。
 * 注意：这里只按 SPI1 取 APB2，其余实例取 APB1；而 F4 的 SPI4/5/6 也挂在
 *       APB2，使用这三个实例时实际速率与期望值不符，需另行核对。
 */
static uint32_t stm32_spi_prescaler(SPI_TypeDef *instance, uint32_t baudrate)
{
    uint32_t pclk;
    uint32_t divider;

    if (baudrate == 0U) {
        return SPI_BAUDRATEPRESCALER_2;
    }

    pclk = (instance == SPI1) ? HAL_RCC_GetPCLK2Freq() :
                                HAL_RCC_GetPCLK1Freq();
    divider = (pclk + baudrate - 1U) / baudrate;
    if (divider <= 2U) {
        return SPI_BAUDRATEPRESCALER_2;
    }
    if (divider <= 4U) {
        return SPI_BAUDRATEPRESCALER_4;
    }
    if (divider <= 8U) {
        return SPI_BAUDRATEPRESCALER_8;
    }
    if (divider <= 16U) {
        return SPI_BAUDRATEPRESCALER_16;
    }
    if (divider <= 32U) {
        return SPI_BAUDRATEPRESCALER_32;
    }
    if (divider <= 64U) {
        return SPI_BAUDRATEPRESCALER_64;
    }
    if (divider <= 128U) {
        return SPI_BAUDRATEPRESCALER_128;
    }
    return SPI_BAUDRATEPRESCALER_256;
}

/*
 * 初始化一路 SPI（主机或从机）。
 * 参数：config->id 选 SPI1..6；data_bits 只支持 8/16；cpol/cpha 决定
 *       SPI 模式 0..3；bit_order 决定 MSB/LSB 优先；baudrate 为期望 SCK。
 * 返回：HAL_OK；位宽非法返回 HAL_INVALID_PARAM；已初始化返回
 *       HAL_ALREADY_INIT；Cube 初始化失败返回 HAL_ERROR。
 * 前提：需先使能 SPIx 时钟并把 SCK/MISO/MOSI 配成 AF5（SPI2/3 为 AF5，
 *       具体复用号按芯片数据手册），CS 由软件 GPIO 控制。
 * 说明：NSS 固定软件管理（SPI_NSS_SOFT），多从机需各自片选；
 *       CRC 多项式写 7 但未开启 CRC 计算，实际传输不带 CRC 字节。
 */
int hal_spi_init(hal_spi_t *handle,
                            const hal_spi_config_t *config)
{
    SPI_HandleTypeDef *hspi;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if ((config->data_bits != 8U) && (config->data_bits != 16U)) {
        return HAL_INVALID_PARAM;
    }

    hspi = stm32_spi_instance(config->id);
    if (hspi == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = hspi;
    hspi->Init.Mode = (config->mode == HAL_SPI_MODE_SLAVE) ?
                      SPI_MODE_SLAVE : SPI_MODE_MASTER;
    switch (config->direction) {
    case HAL_SPI_DIRECTION_2LINES_RXONLY:
        hspi->Init.Direction = SPI_DIRECTION_2LINES_RXONLY;
        break;
    case HAL_SPI_DIRECTION_1LINE:
        hspi->Init.Direction = SPI_DIRECTION_1LINE;
        break;
    case HAL_SPI_DIRECTION_2LINES:
    default:
        hspi->Init.Direction = SPI_DIRECTION_2LINES;
        break;
    }
    hspi->Init.DataSize = (config->data_bits == 16U) ?
                          SPI_DATASIZE_16BIT : SPI_DATASIZE_8BIT;
    hspi->Init.CLKPolarity = (config->cpol == HAL_SPI_CPOL_HIGH) ?
                             SPI_POLARITY_HIGH : SPI_POLARITY_LOW;
    hspi->Init.CLKPhase = (config->cpha == HAL_SPI_CPHA_2EDGE) ?
                          SPI_PHASE_2EDGE : SPI_PHASE_1EDGE;
    hspi->Init.NSS = SPI_NSS_SOFT;
    hspi->Init.FirstBit = (config->bit_order == HAL_SPI_BITORDER_LSB) ?
                          SPI_FIRSTBIT_LSB : SPI_FIRSTBIT_MSB;
    hspi->Init.BaudRatePrescaler = stm32_spi_prescaler(hspi->Instance,
                                                    config->baudrate);
    hspi->Init.CRCPolynomial = 7U;

    if (HAL_SPI_Init(hspi) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 关闭 SPI 并把状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：DeInit 只关外设，不会改动此前配置的片选 GPIO 电平，
 *       若 CS 为低电平，从机可能仍被选中，需在调用前拉高。
 */
int hal_spi_deinit(hal_spi_t *handle)
{
    SPI_HandleTypeDef *hspi;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi != NULL) {
        (void)HAL_SPI_DeInit(hspi);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 阻塞发送，长度单位为“数据项”而非字节。
 * 参数：8 位模式下 length 即字节数，16 位模式下为半字数；上限 0xFFFF。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 说明：发送的同时接收寄存器会不断产生数据（被丢弃），主机模式下
 *       必须保证时钟持续输出，因此不能用它读取从机数据，请用 transfer。
 */
int hal_spi_transmit(hal_spi_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_TX;
    status = HAL_SPI_Transmit(hspi, (uint8_t *)data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 阻塞接收，长度单位为“数据项”。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 说明：主机接收时会自动发送哑元（默认 0xFF 或上次数据）来产生时钟；
 *       若从机要求特定命令字节，应改用 transfer 传入真实发送缓冲。
 */
int hal_spi_receive(hal_spi_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_RX;
    status = HAL_SPI_Receive(hspi, (uint8_t *)data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 全双工阻塞传输：边发边收，收发各 length 个数据项。
 * 参数：tx_data/rx_data 均不能为空，length 单位为数据项（<=0xFFFF）。
 * 返回：Cube 状态映射后的结果；参数非法返回 HAL_INVALID_PARAM。
 * 说明：这是 SPI 的标准用法（如读 Flash 时发命令收数据），
 *       两个缓冲区不能重叠；超时后状态置 ERROR，需 abort 才能恢复。
 */
int hal_spi_transfer(hal_spi_t *handle, const void *tx_data,
                                void *rx_data, size_t length, uint32_t timeout)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (tx_data == NULL) || (rx_data == NULL) ||
        (length == 0U) || (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_TX_RX;
    status = HAL_SPI_TransmitReceive(hspi, (uint8_t *)tx_data,
                                     (uint8_t *)rx_data,
                                     (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/*
 * 以 DMA 方式发送。
 * 参数：length 为数据项数（<=0xFFFF）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：必须把 DMA 流挂到 hspi->hdmatx 并使能 DMA 中断；
 *       返回 HAL_OK 仅表示已启动，缓冲区在传输完成前不可修改。
 */
int hal_spi_transmit_dma(hal_spi_t *handle,
                                    const void *data, size_t length)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_SPI_Transmit_DMA(hspi, (uint8_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX;
    }
    return ros_cube_status(status);
}

/*
 * 以 DMA 方式接收。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：hspi->hdmarx 必须已关联 DMA 流并使能中断；
 *       若为单线只读模式还需在 Cube 中打开 BIDIMODE/BIDIOE。
 */
int hal_spi_receive_dma(hal_spi_t *handle, void *data,
                                   size_t length)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_SPI_Receive_DMA(hspi, (uint8_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_RX;
    }
    return ros_cube_status(status);
}

/*
 * 以 DMA 方式全双工传输。
 * 参数：tx_data/rx_data 均不能为空，length 为数据项数。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：hspi->hdmatx 与 hdmarx 都必须已关联；F4 的 SPI 全双工 DMA 需要
 *       两个独立 DMA 流同时工作，任意一路出错都会让状态停在 BUSY。
 */
int hal_spi_transfer_dma(hal_spi_t *handle,
                                    const void *tx_data, void *rx_data,
                                    size_t length)
{
    SPI_HandleTypeDef *hspi;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (tx_data == NULL) || (rx_data == NULL) ||
        (length == 0U) || (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_SPI_TransmitReceive_DMA(hspi, (uint8_t *)tx_data,
                                         (uint8_t *)rx_data,
                                         (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX_RX;
    }
    return ros_cube_status(status);
}

/*
 * 运行中修改 SCK 频率。
 * 返回：HAL_OK；busy 状态返回 HAL_BUSY；参数非法返回 HAL_INVALID_PARAM；
 *       未初始化返回 HAL_NOT_READY。
 * 约束：只能改分频并重新调用 HAL_SPI_Init，因此必须保证当前没有传输在进行，
 *       否则会破坏正在进行的数据帧；修改后配置里的 baudrate 同步更新。
 */
int hal_spi_set_speed(hal_spi_t *handle, uint32_t baudrate)
{
    SPI_HandleTypeDef *hspi;

    if ((handle == NULL) || (baudrate == 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (handle->base.state != HAL_STATE_READY) {
        return HAL_BUSY;
    }

    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    hspi->Init.BaudRatePrescaler = stm32_spi_prescaler(hspi->Instance, baudrate);
    if (HAL_SPI_Init(hspi) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }
    handle->config.baudrate = baudrate;
    return HAL_OK;
}

/*
 * 通过 DeInit + Init 强制复位 SPI。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 用途：清除 OVR/MODF 等错误标志导致的卡死；会中断当前传输。
 */
int hal_spi_abort(hal_spi_t *handle)
{
    SPI_HandleTypeDef *hspi;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hspi = (SPI_HandleTypeDef *)handle->base.instance;
    if (hspi == NULL) {
        return HAL_NOT_READY;
    }

    (void)HAL_SPI_DeInit(hspi);
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_SPI_Init(hspi));
}

/*
 * 查询当前公共状态（RESET/READY/BUSY_TX/BUSY_RX/BUSY_TX_RX/ERROR）。
 * 返回：状态枚举；handle 为空按 RESET 处理。
 */
hal_state_e hal_spi_get_state(hal_spi_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}


#endif /* ROS_STM32_F4 */
