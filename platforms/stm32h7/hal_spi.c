/*
 * hal_spi.c - STM32H7 SPI HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 SPI1..SPI6；
 * hal_spi_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* H7 最多 SPI1~SPI6 六路，句柄表按上限静态分配。 */
#define STM32_SPI_COUNT    6U

/* 每路 SPI 的 Cube 句柄，必须常驻静态区（HAL 保存其指针）。
 * 其中 SPI1/SPI4/SPI5/SPI6 的复位与时钟分属不同 APB 域，由板级时钟配置负责。 */
static SPI_HandleTypeDef s_hspi[STM32_SPI_COUNT];

/* 编号到 SPI 外设基址的映射，芯片缺失的实例保持 NULL。 */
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

/* 取静态 SPI 句柄：清零后只填 Instance。清零同时把 hspi->State 复位为
 * RESET，使 HAL 认为该外设未初始化，后续 HAL_SPI_Init 才会真正下发配置。 */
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

/* 由目标波特率反算最接近的预分频编码（只能取 2 的幂：2~256）。
 * 分频比按“向上取整”计算，因此实际 SCK 一定不高于请求值，避免超出从机
 * 能力；无法整除时实际速率会偏低。
 * 时钟源假设：SPI1 挂 APB2(PCLK2)，其余挂 APB1(PCLK1)。若板级把 SPI 内核
 * 时钟切到 PLL1Q/APB4（SPI4~SPI6 在 H7 上实际位于 APB2/APB4），此处估算
 * 会偏大，需按实际时钟树修正。
 * baudrate 为 0 时返回最小分频，避免除零。 */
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

/* 初始化一路 SPI：按 id 取句柄，配置主/从、单/双线、数据宽度、CPOL/CPHA、
 * 位序与波特率预分频，然后 HAL_SPI_Init()。
 * NSS 固定为软件模式（SPI_NSS_SOFT）：片选必须由驱动用 GPIO 控制，硬件 NSS
 * 在多从机或需要自定义时序时不可用。
 * 前提：SCK/MOSI/MISO 已配为对应 AF，片选 GPIO 已配置；从机模式下还需
 * 保证外部主机提供时钟。
 * CRC 多项式写了 7 但未使能 CRC 计算，字段不参与传输，仅为满足 HAL 结构。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_ERROR。
 * 数据宽度只支持 8/16 位，长度参数一律按“数据帧个数”解释。 */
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

/* 关闭 SPI 并复位句柄；不会改变引脚复用配置，也不会拉高片选 GPIO，
 * 需要时由调用方自行释放 CS。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 阻塞发送：只发不收，MISO 上的数据被丢弃（全双工外设仍会移位）。
 * 长度按数据帧计（8/16 位），受 Cube HAL 的 uint16_t 计数限制。
 * 前提：片选已由调用方拉低；传输中不得有其他任务操作同一 SPI。
 * 传输期间状态置 BUSY_TX，结束后恢复 READY 或置 ERROR。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 阻塞接收：由硬件发送哑元（0xFF 或 0x00，取决于 HAL 实现）以产生时钟。
 * 长度按数据帧计，受 uint16_t 限制；期间状态为 BUSY_RX。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 全双工阻塞传输：边发边收，适合“命令+回读”的传感器时序。
 * tx_data 与 rx_data 必须是两个独立缓冲（HAL 不允许同一地址同时收发）。
 * 长度按数据帧计且两端长度相同；期间状态为 BUSY_TX_RX。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* DMA 发送：调用即返回，完成由 SPI/DMA 中断回调通知。
 * 约束：data 缓冲在传输结束前不得修改或释放；片选需保持低电平直到回调
 * 通知完成，提前拉高会截断最后一个字节。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* DMA 接收：由硬件发哑元产生时钟，数据经 DMA 写入 data。
 * 约束：data 缓冲在完成回调前保持有效；长度按数据帧计。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* DMA 全双工传输：需要同时占用 SPI 的 TX/RX 两条 DMA 流，任一未绑定都会
 * 在 HAL 内部返回错误。完成后状态由回调方改回 READY。
 * 约束：两个缓冲在传输期间必须保持有效且互不重叠。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 运行期改变波特率：重算预分频后重新调用 HAL_SPI_Init() 生效。
 * 限制：必须处于 READY（总线空闲）；传输中改 SCK 会破坏正在进行的帧，
 * 因此非 READY 时返回 HAL_BUSY。重新 Init 会重跑 MspInit，若板级在其中
 * 做了额外初始化需注意副作用。实际速率仍为不超过 baudrate 的 2 的幂分频。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_BUSY / HAL_ERROR。 */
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

/* 中止并重新初始化 SPI：DeInit 会关闭 SPE 并清空 FIFO，用于从 OVR/MODF
 * 等错误中恢复；随后用缓存的 Init 参数重建。
 * 注意 DeInit 不会回收片选，若 CS 仍为低，从机会认为传输未结束。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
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

/* 返回句柄当前状态；空句柄按 RESET 处理。 */
hal_state_e hal_spi_get_state(hal_spi_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}


#endif /* ROS_STM32_H7 */
