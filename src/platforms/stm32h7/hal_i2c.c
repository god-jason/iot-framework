/*
 * hal_i2c.c - STM32H7 I2C HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 I2C1..I2C4；
 * hal_i2c_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* H7 最多 I2C1~I2C4 四路（小容量型号可能少于 4 路），句柄表按上限静态分配。 */
#define STM32_I2C_COUNT    4U

/* 每路 I2C 的 Cube 句柄，必须常驻静态区（HAL 内部保存指针）。
 * I2C4 位于低功耗域，使用前还需额外使能其电源/时钟。 */
static I2C_HandleTypeDef s_hi2c[STM32_I2C_COUNT];

/* 编号到 I2C 外设基址的映射，芯片缺失的实例保持 NULL。 */
static I2C_TypeDef *const s_i2c_inst[STM32_I2C_COUNT] = {
    [0] = I2C1,
#ifdef I2C2
    [1] = I2C2,
#endif
#ifdef I2C3
    [2] = I2C3,
#endif
#ifdef I2C4
    [3] = I2C4,
#endif
};

/* 取静态 I2C 句柄：先清零再填 Instance，确保上一轮 Init 留下的 Timing、
 * 地址、状态字段不会带入本次配置。编号越界或实例不存在返回 NULL。 */
static I2C_HandleTypeDef *stm32_i2c_instance(uint8_t instance)
{
    I2C_HandleTypeDef *hi2c;

    if ((instance >= STM32_I2C_COUNT) || (s_i2c_inst[instance] == NULL)) {
        return NULL;
    }
    hi2c = &s_hi2c[instance];
    memset(hi2c, 0, sizeof(*hi2c));
    hi2c->Instance = s_i2c_inst[instance];
    return hi2c;
}

/* 把 7 位从机地址左移一位，凑成 Cube HAL 期望的“8 位格式”地址
 * （bit0 为读写位，函数内部会再覆盖）；10 位地址则原样传递。
 * 调用方始终传真实地址值，不需要自己移位。 */
static uint16_t stm32_i2c_dev_address(hal_i2c_t *handle, uint16_t address)
{
    if ((handle != NULL) &&
        (handle->config.address_mode == HAL_I2C_ADDR_10BIT)) {
        return address;
    }
    return (uint16_t)(address << 1);
}

/*
 * 按 I2C 速度档位与内核时钟估算 H7 的 TIMINGR。
 * 以 0.1us 为基准节拍，误差在标准/快速模式可接受；如板级有精确时序，
 * 可自行覆盖 I2C_HandleTypeDef.Init.Timing。
 * 寄存器位域：PRESC[31:28] 为预分频，SCLDEL[23:20] 为 SDA 建立时间，
 * SDADEL[19:16] 为数据保持时间，SCLH[15:8]/SCLL[7:0] 为高/低电平计数。
 * 这里 SCLDEL 固定 4、SDADEL 固定 2 个节拍，是兼容常见从机的保守取值；
 * 时钟源为 PCLK1，若 I2C 内核时钟被改配到 PLL，需重新计算。
 */
static uint32_t stm32_i2c_timing(uint32_t speed, uint32_t pclk)
{
    uint32_t presc;
    uint32_t tick_ps;
    uint32_t t_low_ps;
    uint32_t t_high_ps;
    uint32_t scll;
    uint32_t sclh;

    if (pclk < 1000000U) {
        pclk = 1000000U;
    }
    presc = pclk / 10000000U;          /* 目标节拍约 0.1us */
    if (presc > 0U) {
        presc -= 1U;
    }
    if (presc > 15U) {
        presc = 15U;
    }
    tick_ps = (uint32_t)((1000000000ULL * (presc + 1U)) / pclk);

    switch (speed) {
    case 400000U:
        t_low_ps = 1300000U;
        t_high_ps = 600000U;
        break;
    case 1000000U:
        t_low_ps = 500000U;
        t_high_ps = 260000U;
        break;
    case 100000U:
    default:
        t_low_ps = 4700000U;
        t_high_ps = 4000000U;
        break;
    }

    scll = (t_low_ps / tick_ps);
    sclh = (t_high_ps / tick_ps);
    if (scll > 0U) {
        scll -= 1U;
    }
    if (sclh > 0U) {
        sclh -= 1U;
    }
    if (scll > 0xFFU) {
        scll = 0xFFU;
    }
    if (sclh > 0xFFU) {
        sclh = 0xFFU;
    }

    return (presc << 28) | (4UL << 20) | (2UL << 16) |
           (sclh << 8) | scll;
}

/* 初始化一路 I2C 主机：按 id 取句柄，用 PCLK1 估算 TIMINGR，再配置自身地址、
 * 7/10 位寻址、双地址关闭、广播关闭、时钟延展允许（NoStretch=DISABLE）。
 * 前提：SCL/SDA 引脚已由板级配置为开漏复用并外接上拉电阻——I2C 总线必须
 * 有上拉，否则 HAL_Init 之后任何传输都会超时。
 * 模拟/数字滤波字段由 memset 保持关闭，长线或强干扰环境应在板级打开。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_ERROR。 */
int hal_i2c_init(hal_i2c_t *handle,
                            const hal_i2c_config_t *config)
{
    I2C_HandleTypeDef *hi2c;
    uint32_t clock_speed;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    hi2c = stm32_i2c_instance(config->id);
    if (hi2c == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = hi2c;

    switch (config->speed) {
    case HAL_I2C_SPEED_FAST:
        clock_speed = 400000U;
        break;
    case HAL_I2C_SPEED_FAST_PLUS:
        clock_speed = 1000000U;
        break;
    case HAL_I2C_SPEED_STANDARD:
    default:
        clock_speed = 100000U;
        break;
    }

    memset(&hi2c->Init, 0, sizeof(hi2c->Init));
    hi2c->Init.Timing = stm32_i2c_timing(clock_speed, HAL_RCC_GetPCLK1Freq());
    hi2c->Init.OwnAddress1 = config->own_address;
    hi2c->Init.AddressingMode =
        (config->address_mode == HAL_I2C_ADDR_10BIT) ?
        I2C_ADDRESSINGMODE_10BIT : I2C_ADDRESSINGMODE_7BIT;
    hi2c->Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    hi2c->Init.OwnAddress2 = 0U;
    hi2c->Init.OwnAddress2Masks = I2C_OA2_NOMASK;
    hi2c->Init.GeneralCallMode = I2C_GENERALCALL_DISABLE;
    hi2c->Init.NoStretchMode = I2C_NOSTRETCH_DISABLE;

    if (HAL_I2C_Init(hi2c) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 关闭 I2C 外设并复位句柄状态；不会释放总线，若从机正拉低 SDA 需另行恢复。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_i2c_deinit(hal_i2c_t *handle)
{
    I2C_HandleTypeDef *hi2c;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c != NULL) {
        (void)HAL_I2C_DeInit(hi2c);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 主机阻塞发送：产生 START + 地址(写) + 数据 + STOP。
 * 长度上限 0xFFFF 是 Cube HAL 的 uint16_t 计数限制；超时单位为毫秒。
 * 传输期间状态置 BUSY_TX，返回后按结果恢复 READY 或置 ERROR。
 * 阻塞式实现占用 CPU，长传输建议改用 DMA 版本。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_master_transmit(hal_i2c_t *handle,
                                       uint16_t address, const uint8_t *data,
                                       size_t length, uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_TX;
    status = HAL_I2C_Master_Transmit(hi2c, stm32_i2c_dev_address(handle, address),
                                     (uint8_t *)data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/* 主机阻塞接收：产生 START + 地址(读) + 数据 + STOP，末尾 NACK 由 HAL 处理。
 * 约束同发送：长度受 0xFFFF 限制，超时以毫秒计，期间状态为 BUSY_RX。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_master_receive(hal_i2c_t *handle,
                                      uint16_t address, uint8_t *data,
                                      size_t length, uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    handle->base.state = HAL_STATE_BUSY_RX;
    status = HAL_I2C_Master_Receive(hi2c, stm32_i2c_dev_address(handle, address),
                                    data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/* 通用“写后读”组合传输，覆盖读寄存器的典型用法。
 * 当 tx 为 1/2 字节且需要接收时，视为“寄存器地址 + 数据”，走 Mem_Read
 * 产生 Repeated Start（无中间 STOP），这是大多数传感器要求的时序；
 * 其它组合退化为两次独立传输，中间会插入 STOP，部分从机会因此复位状态机。
 * 优点：无中间 STOP 可避免总线被其他主机抢占，也避免从机指针被清。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_master_transfer(hal_i2c_t *handle,
                                       uint16_t address,
                                       const uint8_t *tx_data, size_t tx_length,
                                       uint8_t *rx_data, size_t rx_length,
                                       uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if ((tx_length > 0U) && (tx_data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if ((rx_length > 0U) && (rx_data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if ((tx_length > 0xFFFFU) || (rx_length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    if ((tx_length == 0U) && (rx_length == 0U)) {
        return HAL_OK;
    }

    /*
     * 当 tx 长度为 1 或 2 时按“寄存器地址 + 数据”处理，使用 HAL_I2C_Mem_Read
     * 产生 Repeated Start。其它组合退化为两次独立传输（中间有 STOP）。
     */
    if ((rx_length > 0U) && ((tx_length == 1U) || (tx_length == 2U))) {
        uint16_t mem_address;
        uint16_t mem_size;

        if (tx_length == 1U) {
            mem_address = tx_data[0];
            mem_size = I2C_MEMADD_SIZE_8BIT;
        } else {
            mem_address = (uint16_t)(((uint16_t)tx_data[0] << 8) | tx_data[1]);
            mem_size = I2C_MEMADD_SIZE_16BIT;
        }

        handle->base.state = HAL_STATE_BUSY_TX_RX;
        status = HAL_I2C_Mem_Read(hi2c, stm32_i2c_dev_address(handle, address),
                                  mem_address, mem_size, rx_data,
                                  (uint16_t)rx_length, timeout);
        handle->base.state = (status == HAL_OK) ? HAL_STATE_READY :
                                                 HAL_STATE_ERROR;
        return ros_cube_status(status);
    }

    if (tx_length > 0U) {
        handle->base.state = HAL_STATE_BUSY_TX;
        status = HAL_I2C_Master_Transmit(hi2c,
                                         stm32_i2c_dev_address(handle, address),
                                         (uint8_t *)tx_data, (uint16_t)tx_length,
                                         timeout);
        if (status != HAL_OK) {
            handle->base.state = HAL_STATE_ERROR;
            return ros_cube_status(status);
        }
    }

    if (rx_length > 0U) {
        handle->base.state = HAL_STATE_BUSY_RX;
        status = HAL_I2C_Master_Receive(hi2c,
                                        stm32_i2c_dev_address(handle, address),
                                        rx_data, (uint16_t)rx_length, timeout);
        if (status != HAL_OK) {
            handle->base.state = HAL_STATE_ERROR;
            return ros_cube_status(status);
        }
    }

    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 写从机寄存器：寄存器地址宽度只能是 1 或 2 字节（对应 8/16 位内存地址），
 * 其余值直接判非法。底层 HAL_I2C_Mem_Write 会自动插入 Repeated Start 前的
 * 地址写阶段，并在数据后发 STOP。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_mem_write(hal_i2c_t *handle, uint16_t address,
                                 uint16_t reg, uint8_t reg_size,
                                 const uint8_t *data, size_t length,
                                 uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;
    uint16_t mem_size;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if ((reg_size != 1U) && (reg_size != 2U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    mem_size = (reg_size == 2U) ? I2C_MEMADD_SIZE_16BIT :
                                  I2C_MEMADD_SIZE_8BIT;
    handle->base.state = HAL_STATE_BUSY_TX;
    status = HAL_I2C_Mem_Write(hi2c, stm32_i2c_dev_address(handle, address), reg,
                               mem_size, (uint8_t *)data, (uint16_t)length,
                               timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/* 读从机寄存器：先写寄存器地址（Repeated Start）再读数据，无中间 STOP。
 * reg_size 只支持 1/2 字节，与 HAL 的 I2C_MEMADD_SIZE_8/16BIT 对应。
 * reg 为 16 位时按大端顺序发送高字节在前，这是绝大多数器件的约定。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_mem_read(hal_i2c_t *handle, uint16_t address,
                                uint16_t reg, uint8_t reg_size, uint8_t *data,
                                size_t length, uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;
    uint16_t mem_size;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if ((reg_size != 1U) && (reg_size != 2U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    mem_size = (reg_size == 2U) ? I2C_MEMADD_SIZE_16BIT :
                                  I2C_MEMADD_SIZE_8BIT;
    handle->base.state = HAL_STATE_BUSY_RX;
    status = HAL_I2C_Mem_Read(hi2c, stm32_i2c_dev_address(handle, address), reg,
                              mem_size, data, (uint16_t)length, timeout);
    handle->base.state = (status == HAL_OK) ? HAL_STATE_READY : HAL_STATE_ERROR;
    return ros_cube_status(status);
}

/* DMA 方式发送：调用即返回，完成/错误由 DMA 与 I2C 中断回调上报。
 * 前提：该 I2C 已绑定 DMA 流并开启 I2C 事件中断，否则状态会一直停在 BUSY_TX。
 * 约束：data 缓冲区在传输结束前不得被修改或释放（DMA 直接读取）。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_master_transmit_dma(hal_i2c_t *handle,
                                           uint16_t address,
                                           const uint8_t *data, size_t length)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_I2C_Master_Transmit_DMA(hi2c,
                                         stm32_i2c_dev_address(handle, address),
                                         (uint8_t *)data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_TX;
    }
    return ros_cube_status(status);
}

/* DMA 方式接收：调用即返回，需在回调里读取数据。
 * 约束：data 缓冲区在传输结束前必须保持有效；总线异常（NACK/仲裁丢失）
 * 时 HAL 会进入错误状态，需要调用 hal_i2c_abort() 或重新初始化才能恢复。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_master_receive_dma(hal_i2c_t *handle,
                                          uint16_t address, uint8_t *data,
                                          size_t length)
{
    I2C_HandleTypeDef *hi2c;
    HAL_StatusTypeDef status;

    if ((handle == NULL) || (data == NULL) || (length == 0U) ||
        (length > 0xFFFFU)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    status = HAL_I2C_Master_Receive_DMA(hi2c,
                                        stm32_i2c_dev_address(handle, address),
                                        data, (uint16_t)length);
    if (status == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY_RX;
    }
    return ros_cube_status(status);
}

/* 探测从机是否在线：发送地址并等待 ACK，最多尝试 trials 次。
 * 用途：上电自检/热插拔检测。若不发 STOP 的探测会扰乱某些从机状态机，
 * 这里沿用 HAL 默认行为（仅地址 + STOP）。
 * 返回 HAL_OK 表示收到 ACK；失败时返回 ros_cube_status() 映射码（常见为
 * HAL_ERROR/HAL_TIMEOUT），可用于区分“无器件”与“总线故障”。 */
int hal_i2c_is_device_ready(hal_i2c_t *handle,
                                       uint16_t address, uint32_t trials,
                                       uint32_t timeout)
{
    I2C_HandleTypeDef *hi2c;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }
    return ros_cube_status(HAL_I2C_IsDeviceReady(
        hi2c, stm32_i2c_dev_address(handle, address), trials, timeout));
}

/* 总线恢复：标准做法是把 SCL 当作 GPIO 手动输出最多 9 个时钟，直到从机
 * 释放被拉低的 SDA，再补一个 STOP。本实现拿不到 SCL/SDA 引脚信息，
 * 无法安全地切换引脚模式，故恒返回 HAL_NOT_SUPPORTED，需板级自行实现。 */
int hal_i2c_bus_recover(hal_i2c_t *handle)
{
    HAL_UNUSED(handle);
    /* 需要用户提供 SCL/SDA 引脚信息才能做时钟翻转恢复。 */
    return HAL_NOT_SUPPORTED;
}

/* 中止并重新初始化 I2C：DeInit 会释放外设与总线（H7 在 PE=0 时自动产生
 * STOP），随后用缓存的 Init 参数重新 Init，用于从 BUSY/仲裁丢失等异常恢复。
 * 注意：重新 Init 会短暂复位时序配置，正在进行的其它传输会一并失败。
 * 返回 HAL_OK / HAL_NOT_READY / ros_cube_status() 映射码。 */
int hal_i2c_abort(hal_i2c_t *handle)
{
    I2C_HandleTypeDef *hi2c;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    hi2c = (I2C_HandleTypeDef *)handle->base.instance;
    if (hi2c == NULL) {
        return HAL_NOT_READY;
    }

    (void)HAL_I2C_DeInit(hi2c);
    handle->base.state = HAL_STATE_READY;
    return ros_cube_status(HAL_I2C_Init(hi2c));
}

/* 返回句柄当前状态；空句柄按 RESET 处理。仅用于诊断，不反映总线实际电平。 */
hal_state_e hal_i2c_get_state(hal_i2c_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}


#endif /* ROS_STM32_H7 */
