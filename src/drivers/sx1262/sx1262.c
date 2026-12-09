#include <string.h>
#include "sx1262.h"
#include "sx1262_register.h"
#include "ros.h"
#include "common.h"
/* 句柄有效性检查宏：空指针或未初始化时直接返回 HAL_INVALID_PARAM。 */
#define SX126X_CHECK(h) \
    do { if ((h) == NULL || !(h)->initialized) { return (int)HAL_INVALID_PARAM; } } while (0)
/* 等待 BUSY 引脚变为低电平（芯片空闲）；busy 未接时直接成功。
 * 超时 h->timeout_ms 返回 HAL_TIMEOUT，引脚读取失败返回 HAL_IO_ERROR。
 */
static int sx1262_wait_busy(sx1262_handle_t *h)
{
    uint32_t start = hal_tick_get();
    int level;
    if (h->busy == 0U) { return HAL_OK; }
    for (;;) {
        level = hal_gpio_read_level(h->busy);
        if (level < 0) { return (int)HAL_IO_ERROR; }
        if (level == 0) { return HAL_OK; }
        if ((uint32_t)(hal_tick_get() - start) > h->timeout_ms) {
            LOG_ERROR("sx1262", "busy timeout");
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1);
    }
}

/* 发送命令：opcode + 最多 8 字节参数，单次片选内完成。
 * 发送前需等 BUSY 变低；参数超长返回 HAL_INVALID_PARAM。
 * 返回 HAL_OK/HAL_TIMEOUT/HAL_INVALID_PARAM/HAL_IO_ERROR。
 */
static int sx1262_cmd(sx1262_handle_t *h, uint8_t opcode, const uint8_t *params, size_t len)
{
    uint8_t buf[9];
    if (len > 8U) { return (int)HAL_INVALID_PARAM; }
    if (sx1262_wait_busy(h) != HAL_OK) { return (int)HAL_TIMEOUT; }
    buf[0] = opcode; if (len > 0U) { (void)memcpy(&buf[1], params, len); }
    return (hal_spi_dev_write_cs(&h->spi, buf, len + 1U) == HAL_OK)
               ? HAL_OK : (int)HAL_IO_ERROR;
}

/* 读命令：opcode 之后先返回 1 个状态字节，随后才是数据 */
static int sx1262_rd(sx1262_handle_t *h, uint8_t opcode, uint8_t *data, size_t len)
{
    uint8_t status = 0U;
    if (sx1262_wait_busy(h) != HAL_OK) { return (int)HAL_TIMEOUT; }
    hal_spi_dev_select(&h->spi);
    if (hal_spi_dev_write(&h->spi, &opcode, 1U) != HAL_OK ||
        hal_spi_dev_read(&h->spi, &status, 1U) != HAL_OK ||
        hal_spi_dev_read(&h->spi, data, len) != HAL_OK) {
        hal_spi_dev_deselect(&h->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&h->spi);
    return HAL_OK;
}

/* 清除全部中断标志（写 0xFFFF）。 */
static int sx1262_clear_irq(sx1262_handle_t *h)
{
    static const uint8_t all[2] = { 0xFFU, 0xFFU };
    return sx1262_cmd(h, SX126X_CLEAR_IRQ_STATUS, all, 2U);
}

/* 图像校准：按工作频段选择校准频点参数并下发 CalibrateImage，
 * 默认 863..870MHz，实际频段需在 set_frequency 前确定。 */
static void sx1262_calibrate_image(sx1262_handle_t *h)
{
    uint8_t cal[2] = { 0xD7U, 0xDBU };   /* 863..870MHz 默认 */
    if (h->frequency_hz < 470000000U) { cal[0] = 0x6BU; cal[1] = 0x6FU; }
    else if (h->frequency_hz < 779000000U) { cal[0] = 0x75U; cal[1] = 0x81U; }
    else if (h->frequency_hz < 902000000U) { cal[0] = 0xC1U; cal[1] = 0xC5U; }
    else { cal[0] = 0xE1U; cal[1] = 0xE9U; }
    (void)sx1262_cmd(h, SX126X_CALIBRATE_IMAGE, cal, 2U);
}

/* 将毫秒超时编码为 24 位、单位 15.625us 的计数值，饱和到 0xFFFFFF。 */
static void sx1262_timeout_code(uint32_t ms, uint8_t out[3])
{
    uint32_t units = ms * 64U;   /* 单位 15.625us */
    if (units > 0xFFFFFFU) { units = 0xFFFFFFU; }
    out[0] = (uint8_t)(units >> 16); out[1] = (uint8_t)(units >> 8); out[2] = (uint8_t)units;
}

/* 设置射频频率：寄存器值 = freq_hz * 2^25 / 32MHz（大端 4 字节）。
 * 有效范围按变体区分（SX1262/868MHz 与 SX1268/433MHz）。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int sx1262_set_frequency(sx1262_handle_t *h, uint32_t frequency_hz)
{
    uint8_t p[4];
    uint32_t rf;
    SX126X_CHECK(h);
    if (frequency_hz < ((h->variant == SX1262_VARIANT_SX1268) ? SX1268_FREQ_MIN_HZ
                                                               : SX1262_FREQ_MIN_HZ) ||
        frequency_hz > ((h->variant == SX1262_VARIANT_SX1268) ? SX1268_FREQ_MAX_HZ
                                                               : SX1262_FREQ_MAX_HZ)) {
        return (int)HAL_INVALID_PARAM;
    }
    rf = (uint32_t)(((uint64_t)frequency_hz * SX126X_FREQ_MUL) / SX126X_XTAL_FREQ_HZ);
    p[0] = (uint8_t)(rf >> 24); p[1] = (uint8_t)(rf >> 16);
    p[2] = (uint8_t)(rf >> 8); p[3] = (uint8_t)rf;
    if (sx1262_cmd(h, SX126X_SET_RF_FREQUENCY, p, 4U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    h->frequency_hz = frequency_hz;
    return HAL_OK;
}

/* 设置 LoRa 调制参数：扩频因子 5..12、带宽 125/250/500kHz、编码率 1..4。
 * SF>=11 且带宽 125kHz 时自动打开 LDRO（低数据率优化）。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int sx1262_set_modulation(sx1262_handle_t *h, uint8_t sf, uint32_t bw_hz, uint8_t cr)
{
    uint8_t p[4];
    SX126X_CHECK(h);
    if (sf < 5U || sf > 12U || cr < 1U || cr > 4U) { return (int)HAL_INVALID_PARAM; }
    p[1] = (bw_hz == 125000U) ? SX126X_BW_125KHZ
         : (bw_hz == 250000U) ? SX126X_BW_250KHZ
         : (bw_hz == 500000U) ? SX126X_BW_500KHZ : 0xFFU;
    if (p[1] == 0xFFU) { return (int)HAL_INVALID_PARAM; }
    p[0] = sf; p[2] = cr;
    p[3] = (sf >= 11U && bw_hz == 125000U) ? 1U : 0U;   /* LDRO */
    if (sx1262_cmd(h, SX126X_SET_MODULATION_PARAMS, p, 4U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    h->spreading_factor = sf;
    h->bandwidth_hz = bw_hz;
    h->coding_rate = cr;
    return HAL_OK;
}

/* 切换芯片模式：STANDBY_RC、SLEEP（warm start）、TX（按 timeout_ms 超时）、
 * RX 连续接收（0xFFFFFF 表示不超时）。其他模式返回 HAL_INVALID_PARAM。
 */
int sx1262_set_mode(sx1262_handle_t *h, sx1262_mode_e mode)
{
    uint8_t p[3] = { 0U, 0U, 0U };
    SX126X_CHECK(h);
    if (mode == SX1262_MODE_STANDBY) { return sx1262_cmd(h, SX126X_SET_STANDBY, p, 1U); }
    if (mode == SX1262_MODE_SLEEP) {   /* warm start */
        p[0] = 0x04U;
        return sx1262_cmd(h, SX126X_SET_SLEEP, p, 1U);
    }
    if (mode == SX1262_MODE_TX) {
        sx1262_timeout_code(h->timeout_ms, p);
        return sx1262_cmd(h, SX126X_SET_TX, p, 3U);
    }
    if (mode == SX1262_MODE_RX) {   /* 连续接收 */
        p[0] = 0xFFU; p[1] = 0xFFU; p[2] = 0xFFU;
        return sx1262_cmd(h, SX126X_SET_RX, p, 3U);
    }
    return (int)HAL_INVALID_PARAM;
}

/* 发送一包 LoRa 数据（len 不超过 SX126X_PAYLOAD_MAX）。
 * 流程：STDBY_RC -> WriteBuffer(offset=0) -> SetPacketParams（前导码、显式头、
 * 长度、CRC 开）-> 清中断 -> SetTx -> 轮询 IRQ：TX_DONE 成功、TIMEOUT 超时；
 * 软件超时为 timeout_ms + 50ms 余量。
 * 返回 HAL_INVALID_PARAM/HAL_TIMEOUT/HAL_IO_ERROR/HAL_OK。
 */
int sx1262_send(sx1262_handle_t *h, const uint8_t *data, size_t len)
{
    uint8_t p[8];
    uint8_t irq[2] = { 0U, 0U };
    uint32_t start;
    SX126X_CHECK(h);
    if (data == NULL || len == 0U || len > SX126X_PAYLOAD_MAX) {
        return (int)HAL_INVALID_PARAM;
    }
    p[0] = SX126X_STDBY_RC;   /* 发送前回到 STDBY_RC */
    if (sx1262_cmd(h, SX126X_SET_STANDBY, p, 1U) != HAL_OK) { return (int)HAL_IO_ERROR; }
    /* WriteBuffer：opcode + offset + payload */
    if (sx1262_wait_busy(h) != HAL_OK) { return (int)HAL_TIMEOUT; }
    p[0] = SX126X_WRITE_BUFFER; p[1] = 0x00U;
    hal_spi_dev_select(&h->spi);
    if (hal_spi_dev_write(&h->spi, p, 2U) != HAL_OK ||
        hal_spi_dev_write(&h->spi, data, len) != HAL_OK) {
        hal_spi_dev_deselect(&h->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&h->spi);
    /* SetPacketParams：前导码/显式包头/长度/CRC 开/IQ 不反转 */
    p[0] = (uint8_t)(h->preamble_len >> 8); p[1] = (uint8_t)h->preamble_len;
    p[2] = 0x00U; p[3] = (uint8_t)len; p[4] = 0x01U; p[5] = 0x00U;
    if (sx1262_cmd(h, SX126X_SET_PACKET_PARAMS, p, 6U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    (void)sx1262_clear_irq(h);
    sx1262_timeout_code(h->timeout_ms, p);
    if (sx1262_cmd(h, SX126X_SET_TX, p, 3U) != HAL_OK) { return (int)HAL_IO_ERROR; }
    start = hal_tick_get();
    for (;;) {
        uint16_t status;

        if (sx1262_rd(h, SX126X_GET_IRQ_STATUS, irq, 2U) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        /* GET_IRQ_STATUS 为 2 字节、高字节先出 */
        status = (uint16_t)(((uint16_t)irq[0] << 8) | (uint16_t)irq[1]);
        if ((status & SX126X_IRQ_TX_DONE) != 0U) {
            (void)sx1262_clear_irq(h);
            return HAL_OK;
        }
        if ((status & SX126X_IRQ_TIMEOUT) != 0U) {
            (void)sx1262_clear_irq(h);
            return (int)HAL_TIMEOUT;
        }
        if ((uint32_t)(hal_tick_get() - start) > h->timeout_ms + 50U) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1);
    }
}

/* 非阻塞收包：先查 IRQ，TIMEOUT 返回 HAL_TIMEOUT，无 RX_DONE 返回 HAL_NOT_READY，
 * CRC 错误返回 HAL_CRC_ERROR；随后读 RX 缓冲状态（长度 + 起始偏移），
 * 缓冲不足返回 HAL_OVERFLOW，否则按偏移读回数据并清中断。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_READY/HAL_TIMEOUT/HAL_CRC_ERROR/HAL_OVERFLOW/HAL_IO_ERROR/HAL_OK。
 */
int sx1262_poll(sx1262_handle_t *h, uint8_t *data, size_t len, size_t *received)
{
    uint8_t irq[2] = { 0U, 0U };
    uint8_t st[2] = { 0U, 0U };
    uint16_t status;

    SX126X_CHECK(h);
    if (data == NULL || len == 0U) { return (int)HAL_INVALID_PARAM; }
    if (sx1262_rd(h, SX126X_GET_IRQ_STATUS, irq, 2U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    status = (uint16_t)(((uint16_t)irq[0] << 8) | (uint16_t)irq[1]);
    if ((status & SX126X_IRQ_TIMEOUT) != 0U) {
        (void)sx1262_clear_irq(h);
        return (int)HAL_TIMEOUT;
    }
    if ((status & SX126X_IRQ_RX_DONE) == 0U) { return (int)HAL_NOT_READY; }
    if ((status & SX126X_IRQ_CRC_ERR) != 0U) {
        (void)sx1262_clear_irq(h);
        return (int)HAL_CRC_ERROR;
    }
    if (sx1262_rd(h, SX126X_GET_RX_BUFFER_STATUS, st, 2U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (len < st[0]) {
        (void)sx1262_clear_irq(h);
        return (int)HAL_OVERFLOW;
    }
    if (sx1262_wait_busy(h) != HAL_OK) { return (int)HAL_TIMEOUT; }
    irq[0] = SX126X_READ_BUFFER; irq[1] = st[1];
    hal_spi_dev_select(&h->spi);
    if (hal_spi_dev_write(&h->spi, irq, 2U) != HAL_OK ||
        hal_spi_dev_read(&h->spi, data, st[0]) != HAL_OK) {
        hal_spi_dev_deselect(&h->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&h->spi);
    (void)sx1262_clear_irq(h);
    if (received != NULL) { *received = st[0]; }
    return HAL_OK;
}

/* 按指定芯片变体初始化 SX1262/SX1268（SPI 接口）。
 * spi：SPI 设备；cs：片选（0 由 SPI 外设管理）；busy/reset：必须提供；
 * dio1：中断引脚（可选）；variant：决定默认频段（433.92MHz 或 868MHz）。
 * 流程：配置引脚 -> 硬复位（1ms 低/10ms 高）并等 BUSY -> 设 DC-DC 供电、
 * DIO2 驱动射频开关、STDBY_RC、图像校准、LoRa 包类型（回读自检）
 * -> PA 配置/缓冲基址/DIO 中断映射/TX 功率与 200us 上升沿
 * -> 设置默认频率与调制参数。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_IO_ERROR/HAL_OK。
 */
int sx1262_init_variant(sx1262_handle_t *handle, hal_spi_t *spi, uint16_t cs,
                        uint16_t busy, uint16_t reset, uint16_t dio1,
                        sx1262_variant_e variant)
{
    uint8_t p[8];
    if (handle == NULL || spi == NULL || busy == 0U || reset == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    (void)memset(handle, 0, sizeof(*handle));
    handle->spi.handle = spi; handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->busy = busy; handle->reset = reset; handle->dio1 = dio1;
    handle->variant = variant;
    handle->frequency_hz = (variant == SX1262_VARIANT_SX1268) ? 433920000U : 868000000U;
    handle->spreading_factor = 7U; handle->bandwidth_hz = 125000U;
    handle->coding_rate = 1U; handle->tx_power_dbm = 14;
    handle->preamble_len = 8U; handle->timeout_ms = 1000U;
    if ((cs != 0U && hal_gpio_config_output(cs, HAL_GPIO_HIGH) != HAL_OK) ||
        hal_gpio_config_output(reset, HAL_GPIO_HIGH) != HAL_OK ||
        hal_gpio_config_input(busy, HAL_GPIO_NOPULL) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (dio1 != 0U && hal_gpio_config_input(dio1, HAL_GPIO_NOPULL) != HAL_OK) { return (int)HAL_IO_ERROR; }
    (void)hal_gpio_write(reset, HAL_GPIO_LOW); ros_sleep_ms(1U);   /* 硬复位 */
    (void)hal_gpio_write(reset, HAL_GPIO_HIGH); ros_sleep_ms(10U);
    if (sx1262_wait_busy(handle) != HAL_OK) {
        LOG_ERROR("sx1262", "reset failed"); return (int)HAL_NOT_FOUND;
    }
    handle->initialized = true;
    p[0] = SX126X_REGULATOR_DC_DC;
    (void)sx1262_cmd(handle, SX126X_SET_REGULATOR_MODE, p, 1U);
    p[0] = 0x01U;   /* DIO2 驱动射频开关 */
    (void)sx1262_cmd(handle, SX126X_SET_DIO2_AS_RF_SWITCH, p, 1U);
    p[0] = SX126X_STDBY_RC;
    (void)sx1262_cmd(handle, SX126X_SET_STANDBY, p, 1U);
    sx1262_calibrate_image(handle);
    p[0] = SX126X_PACKET_TYPE_LORA;
    (void)sx1262_cmd(handle, SX126X_SET_PACKET_TYPE, p, 1U);
    /* SPI 自检：回读包类型，失败说明总线/器件异常 */
    if (sx1262_rd(handle, SX126X_GET_PACKET_TYPE, p, 1U) != HAL_OK ||
        p[0] != SX126X_PACKET_TYPE_LORA) {
        handle->initialized = false;
        LOG_ERROR("sx1262", "device not responding");
        return (int)HAL_NOT_FOUND;
    }
    /* PA：dutyCycle=0x04, hpMax=0x07, deviceSel=0x00(SX1262), paLut=0x01 */
    p[0] = 0x04U; p[1] = 0x07U; p[2] = 0x00U; p[3] = 0x01U;
    (void)sx1262_cmd(handle, SX126X_SET_PA_CONFIG, p, 4U);
    p[0] = 0x00U; p[1] = 0x00U;   /* TX/RX buffer 基址 */
    (void)sx1262_cmd(handle, SX126X_SET_BUFFER_BASE_ADDR, p, 2U);
    /* 全局/DIO1 中断：TxDone|RxDone|CrcErr|Timeout */
    p[0] = 0x43U; p[1] = 0x02U; p[2] = 0x43U; p[3] = 0x02U;
    p[4] = 0x00U; p[5] = 0x00U; p[6] = 0x00U; p[7] = 0x00U;
    (void)sx1262_cmd(handle, SX126X_SET_DIO_IRQ_PARAMS, p, 8U);
    p[0] = (uint8_t)handle->tx_power_dbm; p[1] = SX126X_PA_RAMP_200US;
    (void)sx1262_cmd(handle, SX126X_SET_TX_PARAMS, p, 2U);
    if (sx1262_set_frequency(handle, handle->frequency_hz) != HAL_OK ||
        sx1262_set_modulation(handle, handle->spreading_factor, handle->bandwidth_hz,
                              handle->coding_rate) != HAL_OK) {
        handle->initialized = false;
        return (int)HAL_IO_ERROR;
    }
    LOG_INFO("sx1262", "ok, variant=%d, %u Hz", (int)variant, (unsigned)handle->frequency_hz);
    return HAL_OK;
}

/* 以 SX1262 变体初始化（默认 868MHz 频段），参数含义见 init_variant。 */
int sx1262_init(sx1262_handle_t *handle, hal_spi_t *spi, uint16_t cs,
                uint16_t busy, uint16_t reset, uint16_t dio1)
{
    return sx1262_init_variant(handle, spi, cs, busy, reset, dio1, SX1262_VARIANT_SX1262);
}

/* 反初始化：进入睡眠（warm start）并清除初始化标志。 */
int sx1262_deinit(sx1262_handle_t *handle)
{
    if (handle == NULL) { return (int)HAL_INVALID_PARAM; }
    if (handle->initialized) { (void)sx1262_set_mode(handle, SX1262_MODE_SLEEP); }
    handle->initialized = false; return HAL_OK;
}
