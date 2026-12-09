#include "nrf24l01.h"
#include "nrf24l01_register.h"
#include "ros.h"
#include "common.h"
#define NRF_REG_MASK   0x1FU
#define NRF_IRQ_CLEAR  0x70U
/* 句柄有效性检查宏：空指针或未初始化时直接返回 HAL_INVALID_PARAM。 */
#define NRF_CHECK(h) \
    do { if ((h) == NULL || !(h)->initialized) { return (int)HAL_INVALID_PARAM; } } while (0)

/* 写寄存器：先发 W_REGISTER|reg（reg 取低 5 位），同一次片选内紧跟数据。 */
static int nrf24l01_write_reg(nrf24l01_handle_t *h, uint8_t reg,
                              const uint8_t *data, size_t len)
{
    uint8_t cmd = (uint8_t)(NRF24L01_CMD_W_REGISTER | (reg & NRF_REG_MASK));
    int ret;
    hal_spi_dev_select(&h->spi);
    ret = hal_spi_dev_write(&h->spi, &cmd, 1U);
    if (ret == HAL_OK) {
        ret = hal_spi_dev_write(&h->spi, data, len);
    }
    hal_spi_dev_deselect(&h->spi);
    return (ret == HAL_OK) ? HAL_OK : (int)HAL_IO_ERROR;
}

/* 写单字节寄存器的便捷封装。 */
static int nrf24l01_write_reg8(nrf24l01_handle_t *h, uint8_t reg, uint8_t value)
{
    return nrf24l01_write_reg(h, reg, &value, 1U);
}

/* 读寄存器：先发 R_REGISTER|reg，再连续读 len 字节。 */
static int nrf24l01_read_reg(nrf24l01_handle_t *h, uint8_t reg, uint8_t *data, size_t len)
{
    uint8_t cmd = (uint8_t)(NRF24L01_CMD_R_REGISTER | (reg & NRF_REG_MASK));
    hal_spi_dev_select(&h->spi);
    if (hal_spi_dev_write(&h->spi, &cmd, 1U) != HAL_OK ||
        hal_spi_dev_read(&h->spi, data, len) != HAL_OK) {
        hal_spi_dev_deselect(&h->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&h->spi);
    return HAL_OK;
}

/* 发送单字节命令；status 非空时带回命令期间移出的 STATUS 字节。 */
static int nrf24l01_cmd(nrf24l01_handle_t *h, uint8_t cmd, uint8_t *status)
{
    uint8_t rx = 0U;
    hal_spi_dev_select(&h->spi);
    if (hal_spi_dev_transfer(&h->spi, &cmd, &rx, 1U) != HAL_OK) {
        hal_spi_dev_deselect(&h->spi);
        LOG_ERROR("nrf24l01", "spi cmd 0x%02X failed", cmd);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&h->spi);
    if (status != NULL) {
        *status = rx;
    }
    return HAL_OK;
}

/* 切换工作模式：通过 CONFIG 的 PWR_UP/PRIM_RX 位控制。
 * POWER_DOWN：清 PWR_UP 并拉低 CE；RX：置 PWR_UP+PRIM_RX，稳定 1ms 后拉高 CE；
 * STANDBY/TX：置 PWR_UP、清 PRIM_RX 并拉低 CE。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int nrf24l01_set_mode(nrf24l01_handle_t *handle, nrf24l01_mode_e mode)
{
    uint8_t config = 0U;
    NRF_CHECK(handle);
    if (nrf24l01_read_reg(handle, NRF24L01_REG_CONFIG, &config, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (mode == NRF24L01_MODE_POWER_DOWN) {
        config = (uint8_t)(config & ~NRF24L01_CONFIG_PWR_UP);
        (void)hal_gpio_write(handle->ce, HAL_GPIO_LOW);
    } else if (mode == NRF24L01_MODE_RX) {
        config |= (uint8_t)(NRF24L01_CONFIG_PWR_UP | NRF24L01_CONFIG_PRIM_RX);
    } else if (mode == NRF24L01_MODE_STANDBY || mode == NRF24L01_MODE_TX) {
        config = (uint8_t)((config & ~NRF24L01_CONFIG_PRIM_RX) | NRF24L01_CONFIG_PWR_UP);
        (void)hal_gpio_write(handle->ce, HAL_GPIO_LOW);
    } else {
        return (int)HAL_INVALID_PARAM;
    }
    if (nrf24l01_write_reg8(handle, NRF24L01_REG_CONFIG, config) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (mode == NRF24L01_MODE_RX) {
        ros_sleep_ms(1);
        (void)hal_gpio_write(handle->ce, HAL_GPIO_HIGH);
    }
    return HAL_OK;
}

/* 设置射频频率：RF_CH = (frequency_khz - 2400MHz) / 1MHz，
 * 有效范围 NRF24L01_FREQ_BASE_KHZ..NRF24L01_FREQ_MAX_KHZ。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int nrf24l01_set_frequency(nrf24l01_handle_t *handle, uint32_t frequency_khz)
{
    uint8_t channel;
    NRF_CHECK(handle);
    if (frequency_khz < NRF24L01_FREQ_BASE_KHZ || frequency_khz > NRF24L01_FREQ_MAX_KHZ) {
        return (int)HAL_INVALID_PARAM;
    }
    channel = (uint8_t)((frequency_khz - NRF24L01_FREQ_BASE_KHZ) / NRF24L01_FREQ_STEP_KHZ);
    if (channel > NRF24L01_CHANNEL_MAX ||
        nrf24l01_write_reg8(handle, NRF24L01_REG_RF_CH, channel) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    handle->channel = channel;
    return HAL_OK;
}

/* 设置收发地址：SETUP_AW 写 width-2（支持 3..5 字节），
 * 同时写入 TX_ADDR 与 RX_ADDR_P0 以支持自动应答。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int nrf24l01_set_address(nrf24l01_handle_t *handle, const uint8_t *address, uint8_t width)
{
    NRF_CHECK(handle);
    if (address == NULL || width < NRF24L01_ADDR_WIDTH_MIN || width > NRF24L01_ADDR_WIDTH_MAX) {
        return (int)HAL_INVALID_PARAM;
    }
    if (nrf24l01_write_reg8(handle, NRF24L01_REG_SETUP_AW, (uint8_t)(width - 2U)) != HAL_OK ||
        nrf24l01_write_reg(handle, NRF24L01_REG_TX_ADDR, address, width) != HAL_OK ||
        nrf24l01_write_reg(handle, NRF24L01_REG_RX_ADDR_P0, address, width) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    handle->address_width = width;
    return HAL_OK;
}

/* 发送一包数据（len 不超过 payload_size）。
 * 流程：待机 -> 清 TX FIFO 与中断 -> 写 TX_PAYLOAD -> CE 拉高 1ms 触发发射
 * -> 轮询 STATUS：TX_DS 成功、MAX_RT 重传超限失败；轮询超过 timeout_ms 返回 HAL_TIMEOUT。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_TIMEOUT/HAL_OK。
 */
int nrf24l01_send(nrf24l01_handle_t *handle, const uint8_t *data, size_t len)
{
    uint8_t cmd = NRF24L01_CMD_W_TX_PAYLOAD;
    uint8_t status = 0U;
    uint32_t start;
    int ret;

    NRF_CHECK(handle);
    if (data == NULL || len == 0U || len > handle->payload_size) {
        return (int)HAL_INVALID_PARAM;
    }
    if (nrf24l01_set_mode(handle, NRF24L01_MODE_STANDBY) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_TX, NULL);
    (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF_IRQ_CLEAR);
    hal_spi_dev_select(&handle->spi);
    ret = hal_spi_dev_write(&handle->spi, &cmd, 1U);
    if (ret == HAL_OK) {
        ret = hal_spi_dev_write(&handle->spi, data, len);
    }
    hal_spi_dev_deselect(&handle->spi);
    if (ret != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    /* CE 高电平脉冲触发发射 */
    (void)hal_gpio_write(handle->ce, HAL_GPIO_HIGH);
    ros_sleep_ms(1);
    (void)hal_gpio_write(handle->ce, HAL_GPIO_LOW);
    start = hal_tick_get();
    for (;;) {
        if (nrf24l01_cmd(handle, NRF24L01_CMD_NOP, &status) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        if ((status & NRF24L01_STATUS_TX_DS) != 0U) {
            (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF24L01_STATUS_TX_DS);
            return HAL_OK;
        }
        if ((status & NRF24L01_STATUS_MAX_RT) != 0U) {
            (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF24L01_STATUS_MAX_RT);
            (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_TX, NULL);
            return (int)HAL_IO_ERROR;
        }
        if ((uint32_t)(hal_tick_get() - start) > handle->timeout_ms) {
            (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_TX, NULL);
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1);
    }
}

/* 非阻塞收包：NOP 读取 STATUS，无 RX_DR 或接收管道为空返回 HAL_NOT_READY。
 * 调用方缓冲不足时丢弃整包（清 RX FIFO）并返回 HAL_OVERFLOW；
 * 成功读到 payload_size 字节后清 RX_DR，received 非空时回填长度。
 */
int nrf24l01_poll(nrf24l01_handle_t *handle, uint8_t *data, size_t len, size_t *received)
{
    uint8_t status = 0U;
    uint8_t cmd = NRF24L01_CMD_R_RX_PAYLOAD;
    size_t width;

    NRF_CHECK(handle);
    if (data == NULL || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    if (nrf24l01_cmd(handle, NRF24L01_CMD_NOP, &status) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if ((status & NRF24L01_STATUS_RX_DR) == 0U ||
        ((status & NRF24L01_STATUS_RX_P_NO) >> 1) == NRF24L01_RX_PIPE_EMPTY) {
        return (int)HAL_NOT_READY;
    }
    width = handle->payload_size;
    if (len < width) {
        (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_RX, NULL);
        (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF_IRQ_CLEAR);
        return (int)HAL_OVERFLOW;
    }
    hal_spi_dev_select(&handle->spi);
    if (hal_spi_dev_write(&handle->spi, &cmd, 1U) != HAL_OK ||
        hal_spi_dev_read(&handle->spi, data, width) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);
    (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF24L01_STATUS_RX_DR);
    if (received != NULL) {
        *received = width;
    }
    return HAL_OK;
}

/* 阻塞收包：先切到 RX 模式，然后轮询 poll，直到收到数据或超过 timeout_ms。
 * 返回 poll 的结果；超时返回 HAL_TIMEOUT。
 */
int nrf24l01_recv(nrf24l01_handle_t *handle, uint8_t *data, size_t len,
                  size_t *received, uint32_t timeout_ms)
{
    uint32_t start;
    int ret;

    NRF_CHECK(handle);
    if (data == NULL || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    if (nrf24l01_set_mode(handle, NRF24L01_MODE_RX) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    start = hal_tick_get();
    for (;;) {
        ret = nrf24l01_poll(handle, data, len, received);
        if (ret != (int)HAL_NOT_READY) {
            return ret;
        }
        if ((uint32_t)(hal_tick_get() - start) > timeout_ms) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1);
    }
}

/* 初始化 nRF24L01（SPI 接口）。
 * spi：SPI 设备；cs：片选 GPIO（0 由 SPI 外设管理）；ce：发射/接收使能脚（必须提供）；
 * irq：中断脚（0 表示未接，仅配置为可选项）。
 * 上电等待 Tpor 100ms 后写 SETUP_AW 并回读做在位探测；
 * 随后写入默认配置（自动应答、通道 0、重传、0dBm、固定负载长度），
 * 清中断与 FIFO，最后使能 CRC（2 字节）。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_IO_ERROR/HAL_OK。
 */
int nrf24l01_init(nrf24l01_handle_t *handle, hal_spi_t *spi,
                  uint16_t cs, uint16_t ce, uint16_t irq)
{
    static const uint8_t defaults[][2] = {
        { NRF24L01_REG_EN_AA, 0x01U },
        { NRF24L01_REG_EN_RXADDR, 0x01U },
        { NRF24L01_REG_SETUP_RETR, 0x1AU },
        { NRF24L01_REG_RF_SETUP, NRF24L01_RF_SETUP_PWR_0DBM },
        { NRF24L01_REG_RX_PW_P0, (uint8_t)NRF24L01_PAYLOAD_MAX },
    };
    uint8_t value = 0U;
    size_t i;

    if (handle == NULL || spi == NULL || ce == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->spi.handle = spi;
    handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->ce = ce;
    handle->irq = irq;
    handle->channel = 76U;
    handle->payload_size = (uint8_t)NRF24L01_PAYLOAD_MAX;
    handle->address_width = (uint8_t)NRF24L01_ADDR_WIDTH_MAX;
    handle->timeout_ms = 100U;
    handle->initialized = false;
    if ((cs != 0U && hal_gpio_config_output(cs, HAL_GPIO_HIGH) != HAL_OK) ||
        hal_gpio_config_output(ce, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (irq != 0U && hal_gpio_config_input(irq, HAL_GPIO_PULLUP) != HAL_OK) {
        LOG_WARN("nrf24l01", "irq pin init failed");
    }
    ros_sleep_ms(100U);   /* Tpor */
    /* 器件探测：SETUP_AW 仅 bit1:0 有效，回读必须等于写入值 */
    if (nrf24l01_write_reg8(handle, NRF24L01_REG_SETUP_AW, 0x03U) != HAL_OK ||
        nrf24l01_read_reg(handle, NRF24L01_REG_SETUP_AW, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if ((value & 0x03U) != 0x03U) {
        LOG_ERROR("nrf24l01", "not found (SETUP_AW=0x%02X)", value);
        return (int)HAL_NOT_FOUND;
    }
    for (i = 0U; i < (sizeof(defaults)/sizeof((defaults)[0])); i++) {
        (void)nrf24l01_write_reg8(handle, defaults[i][0], defaults[i][1]);
    }
    (void)nrf24l01_write_reg8(handle, NRF24L01_REG_RF_CH, handle->channel);
    (void)nrf24l01_write_reg8(handle, NRF24L01_REG_STATUS, NRF_IRQ_CLEAR);
    (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_TX, NULL);
    (void)nrf24l01_cmd(handle, NRF24L01_CMD_FLUSH_RX, NULL);
    handle->initialized = true;
    (void)nrf24l01_write_reg8(handle, NRF24L01_REG_CONFIG,
                              (uint8_t)(NRF24L01_CONFIG_EN_CRC | NRF24L01_CONFIG_CRCO));
    return HAL_OK;
}

/* 进入掉电模式并释放 CE 引脚，清除初始化标志。 */
int nrf24l01_deinit(nrf24l01_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)nrf24l01_set_mode(handle, NRF24L01_MODE_POWER_DOWN);
    }
    if (handle->ce != 0U) {
        (void)hal_gpio_deinit(handle->ce);
    }
    handle->initialized = false;
    return HAL_OK;
}
