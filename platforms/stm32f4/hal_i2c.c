/*
 * hal_i2c.c - STM32F4 I2C HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * 编号：config.id = 0..N 依次对应 I2C1/I2C2/I2C3；
 * hal_i2c_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

#define STM32_I2C_COUNT    3U

static I2C_HandleTypeDef s_hi2c[STM32_I2C_COUNT];

static I2C_TypeDef *const s_i2c_inst[STM32_I2C_COUNT] = {
    [0] = I2C1,
#ifdef I2C2
    [1] = I2C2,
#endif
#ifdef I2C3
    [2] = I2C3,
#endif
};

/*
 * 取指定编号的 I2C 静态句柄并填好 Instance。
 * 参数：instance 为 0..2，依次对应 I2C1/I2C2/I2C3。
 * 返回：句柄指针；编号越界或该 I2C 在芯片上不存在时返回 NULL。
 * 注意：每次调用都会 memset 句柄，必须在总线空闲时调用。
 */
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

/*
 * 把 7 位/10 位设备地址转换成 Cube 需要的格式。
 * 说明：7 位地址模式下 Cube 要求地址左移 1 位（最低位留给 R/W），
 *       10 位模式直接传原始 10 位地址，由硬件拆分两个地址字节。
 */
static uint16_t stm32_i2c_dev_address(hal_i2c_t *handle, uint16_t address)
{
    if ((handle != NULL) &&
        (handle->config.address_mode == HAL_I2C_ADDR_10BIT)) {
        return address;
    }
    return (uint16_t)(address << 1);
}

/*
 * 初始化一路 I2C 主机/从机。
 * 参数：config->id 选择 I2C1..3；speed 决定 SCL 频率（100k/400k/1M）；
 *       own_address 为从机自身地址，address_mode 为 7/10 位寻址。
 * 返回：HAL_OK；已初始化返回 HAL_ALREADY_INIT；编号非法返回
 *       HAL_INVALID_PARAM；Cube 初始化失败返回 HAL_ERROR。
 * 时钟：I2C 挂 APB1，需调用前使能 I2Cx 时钟并把 SCL/SDA 配成 AF4 开漏；
 *       总线必须外接上拉（F4 的 I2C 引脚为真开漏，无内部上拉可用）。
 * 约束：DutyCycle 固定 2（Tlow/Thigh=2，符合标准/快速模式）；
 *       关闭时钟延展（NoStretch），从机不会拉低 SCL 拖慢主机；
 *       Fast Plus(1MHz) 需器件支持 FM+ 且上拉足够强，否则波形不达标。
 */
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
    hi2c->Init.ClockSpeed = clock_speed;
    hi2c->Init.DutyCycle = I2C_DUTYCYCLE_2;
    hi2c->Init.OwnAddress1 = config->own_address;
    hi2c->Init.AddressingMode =
        (config->address_mode == HAL_I2C_ADDR_10BIT) ?
        I2C_ADDRESSINGMODE_10BIT : I2C_ADDRESSINGMODE_7BIT;
    hi2c->Init.DualAddressMode = I2C_DUALADDRESS_DISABLE;
    hi2c->Init.OwnAddress2 = 0U;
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

/*
 * 关闭 I2C 并把状态复位为 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 注意：DeInit 会把外设寄存器恢复默认值，正在进行的传输会被打断。
 */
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

/*
 * 主机阻塞发送。
 * 参数：address 为设备地址（7 位时不含读写位）、length 为字节数（<=0xFFFF）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 时序：整个传输期间独占总线，结束后自动发 STOP；timeout 为毫秒超时，
 *       超时后 Cube 会尝试复位外设并返回 HAL_TIMEOUT。
 */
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

/*
 * 主机阻塞接收。
 * 参数：address 为设备地址，length 为要读取的字节数（<=0xFFFF）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 注意：从机需已把寄存器指针指向要读的位置，本函数不做寄存器寻址。
 */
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

/*
 * 通用的“先写后读”复合传输。
 * 参数：tx_data/tx_length 为写阶段，rx_data/rx_length 为读阶段，两者可单独为 0。
 * 返回：HAL_OK；指针为空或长度超 0xFFFF 返回 HAL_INVALID_PARAM；
 *       未初始化返回 HAL_NOT_READY。
 * 时序：写长度恰为 1 或 2 时按“寄存器地址 + 数据”解释，用 Mem_Read 产生
 *       Repeated Start（中间不释放总线）；其它组合退化成两次独立传输，
 *       两次之间有 STOP，对“写命令再读数据”型器件可能不适用。
 */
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

/*
 * 向设备寄存器写一段数据（自动插入寄存器地址字节）。
 * 参数：reg 为寄存器地址，reg_size 只支持 1 或 2 字节；
 *       data/length 为要写入的内容（length 不能为 0）。
 * 返回：HAL_OK；参数非法返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 * 时序：寄存器地址与数据在同一事务内发出，结束时发 STOP。
 */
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

/*
 * 从设备寄存器读一段数据（寄存器地址 + Repeated Start + 读）。
 * 参数：reg 为寄存器地址，reg_size 只支持 1 或 2 字节；length 不能为 0。
 * 返回：HAL_OK；参数非法返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 * 说明：这是绝大多数 I2C 传感器读寄存器的标准时序，适用于 AT24Cxx 等 EEPROM
 *       （注意 EEPROM 跨页写与写周期等待需驱动层另行处理）。
 */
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

/*
 * 以 DMA 方式主机发送。
 * 参数：length 为字节数（<=0xFFFF）。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：必须由用户把已初始化的 DMA 流挂到 hi2c->hdmatx，并使能 DMA 中断；
 *       完成/错误由 HAL_I2C_MasterTxCpltCallback 等回调通知，本适配不派发。
 * 注意：返回 HAL_OK 只表示已启动，传输仍在后台进行；期间不能复用缓冲区。
 */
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

/*
 * 以 DMA 方式主机接收。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 前提：hi2c->hdmarx 必须已关联 DMA 流并使能中断；
 *       传输完成前 data 缓冲区内容无效。
 */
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

/*
 * 探测设备是否应答（发地址后检查 ACK）。
 * 参数：trials 为重试次数，timeout 为每次尝试的毫秒超时。
 * 返回：HAL_OK 表示设备应答；Cube 返回 HAL_ERROR/HAL_TIMEOUT 表示无应答；
 *       未初始化返回 HAL_NOT_READY。
 * 说明：仅做地址探测，不读写任何寄存器；常用于上电自检或热插拔检测。
 */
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

/*
 * 总线死锁恢复（占位）。
 * 返回：恒为 HAL_NOT_SUPPORTED。
 * 说明：标准恢复手法是把手动 GPIO 拉低/释放 SCL 直至从机释放 SDA，
 *       这需要知道 SCL/SDA 的引脚编号，公共句柄中不包含该信息。
 *       若出现 BUSY 卡死，可改用 hal_i2c_abort 复位外设。
 */
int hal_i2c_bus_recover(hal_i2c_t *handle)
{
    HAL_UNUSED(handle);
    /* 需要用户提供 SCL/SDA 引脚信息才能做时钟翻转恢复。 */
    return HAL_NOT_SUPPORTED;
}

/*
 * 通过 DeInit + Init 复位 I2C 外设，用于清除 BUSY/挂死的总线状态。
 * 返回：Cube 状态映射后的结果；未初始化返回 HAL_NOT_READY。
 * 注意：这不会翻转 SCL 去解救被从机拉死的总线；若从机仍占着 SDA，
 *       复位后可能立刻再次进入 BUSY。
 */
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

/*
 * 查询当前公共状态（RESET/READY/BUSY_TX/BUSY_RX/BUSY_TX_RX/ERROR）。
 * 返回：状态枚举；handle 为空按 RESET 处理。
 */
hal_state_e hal_i2c_get_state(hal_i2c_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}


#endif /* ROS_STM32_F4 */
