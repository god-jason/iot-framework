#include "pcf8563.h"
#include "pcf8563_register.h"
#include "ros.h"
#include "common.h"

/* 二进制转 BCD：高 4 位为十位，低 4 位为个位。 */
static uint8_t pcf8563_bin_to_bcd(uint8_t value)
{
    return (uint8_t)(((value / 10U) << 4) | (value % 10U));
}

/* BCD 转二进制：十位 * 10 + 个位。 */
static uint8_t pcf8563_bcd_to_bin(uint8_t value)
{
    return (uint8_t)(((value >> 4) & 0x0FU) * 10U + (value & 0x0FU));
}

/* 初始化 PCF8563（I2C 默认地址 0x51，地址位受掩码限制）。
 * 上电等待 POWER_ON_DELAY_MS 后探测器件，再清 CONTROL1 的 TEST 与 STOP 位，
 * 使时钟正常计数。返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_IO_ERROR/HAL_OK。
 */
int pcf8563_init(pcf8563_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t control = 0U;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? (uint16_t)(address & PCF8563_ADDRESS_MASK)
                                          : PCF8563_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->initialized = false;

    ros_sleep_ms(PCF8563_POWER_ON_DELAY_MS);

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("pcf8563", "probe failed, addr=0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    /* 清除 TEST 与 STOP：使能正常计数 */
    if (hal_i2c_dev_read_reg(&handle->i2c, PCF8563_REG_CONTROL1, &control, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    control = (uint8_t)(control & (uint8_t)~(PCF8563_CTRL1_TEST | PCF8563_CTRL1_STOP));
    if (hal_i2c_dev_write_reg(&handle->i2c, PCF8563_REG_CONTROL1, &control, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("pcf8563", "init ok");
    return HAL_OK;
}

/* 反初始化：仅解除 I2C 绑定，不修改芯片运行状态。
 * 未初始化时返回 HAL_NOT_READY。
 */
int pcf8563_deinit(pcf8563_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (!handle->initialized) {
        return (int)HAL_NOT_READY;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/* 读寄存器透传接口：从 reg 起连续读 len 字节，返回 HAL 错误码。 */
int pcf8563_read(pcf8563_handle_t *handle, uint8_t reg, uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_read_reg(&handle->i2c, reg, data, len);
}

/* 写寄存器透传接口：从 reg 起连续写 len 字节，返回 HAL 错误码。 */
int pcf8563_write(pcf8563_handle_t *handle, uint8_t reg, const uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_write_reg(&handle->i2c, reg, data, len);
}

/* 设置时间：一次写入 0x02 起 7 字节（秒/分/时/日/星期/月/年，均为 BCD）。
 * 年份支持 2000..2199，>=2100 时置月字节的世纪位；
 * 写入前清 STOP 位以确保立即走时。参数越界返回 HAL_INVALID_PARAM。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int pcf8563_set_time(pcf8563_handle_t *handle, const pcf8563_time_t *time)
{
    uint8_t buf[7];
    uint8_t control = 0U;

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (time->year < 2000U || time->year > 2199U ||
        time->month < 1U || time->month > 12U ||
        time->day < 1U || time->day > 31U ||
        time->hour > 23U || time->minute > 59U || time->second > 59U ||
        time->weekday > 6U) {
        return (int)HAL_INVALID_PARAM;
    }

    /* 清除 STOP 位，保证写入后立即开始计数 */
    if (hal_i2c_dev_read_reg(&handle->i2c, PCF8563_REG_CONTROL1, &control, 1U) == HAL_OK) {
        control = (uint8_t)(control & (uint8_t)~PCF8563_CTRL1_STOP);
        (void)hal_i2c_dev_write_reg(&handle->i2c, PCF8563_REG_CONTROL1, &control, 1U);
    }

    buf[0] = pcf8563_bin_to_bcd(time->second);   /* 写时 VL 位置 0 */
    buf[1] = pcf8563_bin_to_bcd(time->minute);
    buf[2] = pcf8563_bin_to_bcd(time->hour);
    buf[3] = pcf8563_bin_to_bcd(time->day);
    buf[4] = time->weekday;
    buf[5] = pcf8563_bin_to_bcd(time->month);
    if (time->year >= 2100U) {
        buf[5] = (uint8_t)(buf[5] | PCF8563_CENTURY_BIT);
    }
    buf[6] = pcf8563_bin_to_bcd((uint8_t)(time->year % 100U));

    if (hal_i2c_dev_write_reg(&handle->i2c, PCF8563_REG_SECONDS, buf, sizeof(buf)) != HAL_OK) {
        LOG_ERROR("pcf8563", "write time failed");
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/* 读取时间：一次读 0x02 起 7 字节并做 BCD 解码；
 * 世纪位决定年份加 100（2000..2199）。
 * 秒寄存器 VL=1 表示曾掉电、时间可能失效，此时仍回填数据但返回 HAL_NOT_READY。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_NOT_READY/HAL_OK。
 */
int pcf8563_get_time(pcf8563_handle_t *handle, pcf8563_time_t *time)
{
    uint8_t buf[7];
    uint16_t year;
    bool voltage_low;

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, PCF8563_REG_SECONDS, buf, sizeof(buf)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    voltage_low = ((buf[0] & PCF8563_VL_FLAG) != 0U);
    year = (uint16_t)(2000U + pcf8563_bcd_to_bin(buf[6]));
    if ((buf[5] & PCF8563_CENTURY_BIT) != 0U) {
        year = (uint16_t)(year + 100U);
    }

    time->second = pcf8563_bcd_to_bin((uint8_t)(buf[0] & 0x7FU));
    time->minute = pcf8563_bcd_to_bin((uint8_t)(buf[1] & PCF8563_MINUTE_MASK));
    time->hour = pcf8563_bcd_to_bin((uint8_t)(buf[2] & PCF8563_HOUR_MASK));
    time->day = pcf8563_bcd_to_bin((uint8_t)(buf[3] & PCF8563_DAY_MASK));
    time->weekday = (uint8_t)(buf[4] & PCF8563_WEEKDAY_MASK);
    time->month = pcf8563_bcd_to_bin((uint8_t)(buf[5] & PCF8563_MONTH_MASK));
    time->year = year;

    /* VL=1 表示供电电压曾过低，时间可能已丢失 */
    if (voltage_low) {
        LOG_WARN("pcf8563", "voltage low flag set, time may be invalid");
        return (int)HAL_NOT_READY;
    }
    return HAL_OK;
}

/* 设置 CLKOUT 输出：freq 为分频编码 0..3（对应 32.768k/1k/32/1Hz），
 * freq=0xFF 表示关闭输出（FE=0）；其他值返回 HAL_INVALID_PARAM。
 */
int pcf8563_set_clkout(pcf8563_handle_t *handle, uint8_t freq)
{
    uint8_t value;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    if (freq == 0xFFU) {
        value = 0x00U;                          /* FE=0 关闭输出 */
    } else if (freq <= PCF8563_CLKOUT_1HZ) {
        value = (uint8_t)(PCF8563_CLKOUT_ENABLE | freq);
    } else {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_write_reg(&handle->i2c, PCF8563_REG_CLKOUT, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}
