#include "ds3231.h"
#include "ds3231_register.h"
#include "ros.h"
#include "common.h"

/*
 * 二进制转 BCD：高半字节十位、低半字节个位。
 * value：0~99 的二进制值。返回 BCD 编码。
 */
static uint8_t ds3231_bin_to_bcd(uint8_t value)
{
    return (uint8_t)(((value / 10U) << 4) | (value % 10U));
}

/*
 * BCD 转二进制：高半字节乘 10 加低半字节。
 * value：BCD 编码。返回二进制值。
 */
static uint8_t ds3231_bcd_to_bin(uint8_t value)
{
    return (uint8_t)(((value >> 4) & 0x0FU) * 10U + (value & 0x0FU));
}

/*
 * 初始化 DS3231 高精度 RTC（I2C 地址默认 0x68）。
 * 等待上电稳定 10ms 后探测器件是否应答。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值
 * （非 0 时按 DS3231_ADDRESS_MASK 掩码）。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无应答 HAL_NOT_FOUND。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int ds3231_init(ds3231_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? (uint16_t)(address & DS3231_ADDRESS_MASK)
                                          : DS3231_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->initialized = false;

    ros_sleep_ms(DS3231_POWER_ON_DELAY_MS);

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("ds3231", "probe failed, addr=0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    handle->initialized = true;
    LOG_INFO("ds3231", "init ok");
    return HAL_OK;
}

/*
 * 反初始化 DS3231：清除初始化标志并解除 I2C 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM；未初始化 HAL_NOT_READY。
 */
int ds3231_deinit(ds3231_handle_t *handle)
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

/*
 * 从指定寄存器连续读取 len 字节（时间寄存器为 BCD 编码）。
 * handle：驱动句柄；reg：起始寄存器；data：输出缓冲；len：长度。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 错误透传。
 */
int ds3231_read(ds3231_handle_t *handle, uint8_t reg, uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_read_reg(&handle->i2c, reg, data, len);
}

/*
 * 向指定寄存器连续写入 len 字节。
 * handle：驱动句柄；reg：起始寄存器；data：待写数据；len：长度。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 错误透传。
 */
int ds3231_write(ds3231_handle_t *handle, uint8_t reg, const uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_write_reg(&handle->i2c, reg, data, len);
}

/*
 * 设置时间：校验字段范围（2000~2199）后转 BCD，从秒寄存器起写 7 字节；
 * 写入前清除 CONTROL 的 EOSC 位保证电池供电时振荡器继续运行，
 * 写入后清除 STATUS 的 OSF 停振标志。年份 ≥2100 时置月寄存器世纪位。
 * handle：驱动句柄；time：待设置的时间。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；写时间失败 HAL_IO_ERROR。
 */
int ds3231_set_time(ds3231_handle_t *handle, const ds3231_time_t *time)
{
    uint8_t buf[7];
    uint8_t control = 0U;
    uint8_t status = 0U;

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (time->year < 2000U || time->year > 2199U ||
        time->month < 1U || time->month > 12U ||
        time->day < 1U || time->day > 31U ||
        time->hour > 23U || time->minute > 59U || time->second > 59U ||
        time->weekday < 1U || time->weekday > 7U) {
        return (int)HAL_INVALID_PARAM;
    }

    /* 清除 EOSC，保证电池供电时振荡器继续运行 */
    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_CONTROL, &control, 1U) == HAL_OK) {
        control = (uint8_t)(control & (uint8_t)~DS3231_CTRL_EOSC);
        (void)hal_i2c_dev_write_reg(&handle->i2c, DS3231_REG_CONTROL, &control, 1U);
    }

    buf[0] = ds3231_bin_to_bcd(time->second);
    buf[1] = ds3231_bin_to_bcd(time->minute);
    buf[2] = ds3231_bin_to_bcd(time->hour);
    buf[3] = time->weekday;
    buf[4] = ds3231_bin_to_bcd(time->day);
    buf[5] = ds3231_bin_to_bcd(time->month);
    if (time->year >= 2100U) {
        buf[5] = (uint8_t)(buf[5] | DS3231_MONTH_CENTURY);
    }
    buf[6] = ds3231_bin_to_bcd((uint8_t)(time->year % 100U));

    if (hal_i2c_dev_write_reg(&handle->i2c, DS3231_REG_SECONDS, buf, sizeof(buf)) != HAL_OK) {
        LOG_ERROR("ds3231", "write time failed");
        return (int)HAL_IO_ERROR;
    }

    /* 清除 OSF：时间已被重新设置，停振标志不再有效 */
    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_STATUS, &status, 1U) == HAL_OK &&
        (status & DS3231_STATUS_OSF) != 0U) {
        status = (uint8_t)(status & (uint8_t)~DS3231_STATUS_OSF);
        (void)hal_i2c_dev_write_reg(&handle->i2c, DS3231_REG_STATUS, &status, 1U);
    }
    return HAL_OK;
}

/*
 * 读取时间：从秒寄存器起读 7 字节并做 BCD 解码；兼容 12 小时制
 * （bit5=PM，12AM 记为 0 点）与 24 小时制；世纪位为 1 时年份加 100。
 * handle：驱动句柄；time：输出时间。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ds3231_get_time(ds3231_handle_t *handle, ds3231_time_t *time)
{
    uint8_t buf[7];
    uint8_t hour;
    uint16_t year;

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_SECONDS, buf, sizeof(buf)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    hour = buf[2];
    if ((hour & DS3231_HOUR_12H_MODE) != 0U) {
        uint8_t h12 = ds3231_bcd_to_bin((uint8_t)(hour & DS3231_HOUR_12H_MASK));
        uint8_t pm = ((hour & DS3231_HOUR_PM) != 0U) ? 1U : 0U;

        if (h12 == 12U) {
            h12 = 0U;
        }
        hour = (uint8_t)(h12 + pm * 12U);
    } else {
        hour = ds3231_bcd_to_bin((uint8_t)(hour & DS3231_HOUR_24H_MASK));
    }

    year = (uint16_t)(2000U + ds3231_bcd_to_bin(buf[6]));
    if ((buf[5] & DS3231_MONTH_CENTURY) != 0U) {
        year = (uint16_t)(year + 100U);
    }

    time->second = ds3231_bcd_to_bin((uint8_t)(buf[0] & 0x7FU));
    time->minute = ds3231_bcd_to_bin(buf[1]);
    time->hour = hour;
    time->weekday = (uint8_t)(buf[3] & DS3231_WEEKDAY_MASK);
    time->day = ds3231_bcd_to_bin((uint8_t)(buf[4] & DS3231_DATE_MASK));
    time->month = ds3231_bcd_to_bin((uint8_t)(buf[5] & DS3231_MONTH_MASK));
    time->year = year;
    return HAL_OK;
}

/*
 * 读取片上温度传感器：若 STATUS.BSY=1 说明正在转换，先等待 200ms；
 * 再读 TEMP_MSB/LSB，整数部分为 MSB 有符号值，小数部分取 LSB 高 2 位 * 0.25℃。
 * handle：驱动句柄；celsius：输出温度（℃）。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ds3231_get_temperature(ds3231_handle_t *handle, float *celsius)
{
    uint8_t reg[2];
    uint8_t status = 0U;
    int8_t integer;

    if (handle == NULL || celsius == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    /* BSY=1 表示正在进行温度转换，等待其结束 */
    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_STATUS, &status, 1U) == HAL_OK &&
        (status & DS3231_STATUS_BSY) != 0U) {
        ros_sleep_ms(DS3231_CONV_DELAY_MS);
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_TEMP_MSB, reg, sizeof(reg)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    integer = (int8_t)reg[0];
    *celsius = (float)integer + (float)(reg[1] >> 6) * DS3231_LSB_CELSIUS;
    return HAL_OK;
}

/*
 * 配置方波输出：先清 CONTROL 的 RS2/RS1/BBSQW，再按 freq 置频率位；
 * freq 为 DS3231_SQW_DISABLE 时关闭输出，否则同时置 BBSQW 保证电池供电也输出。
 * handle：驱动句柄；freq：频率编码。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ds3231_set_square_wave(ds3231_handle_t *handle, uint8_t freq)
{
    uint8_t control = 0U;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (freq > DS3231_SQW_8192HZ && freq != DS3231_SQW_DISABLE) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_CONTROL, &control, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 清 RS2/RS1/BBSQW 位后重新配置 */
    control = (uint8_t)(control & (uint8_t)~(DS3231_CTRL_RS2 | DS3231_CTRL_RS1 |
                                             DS3231_CTRL_BBSQW));
    if (freq != DS3231_SQW_DISABLE) {
        control = (uint8_t)(control | freq);
        control = (uint8_t)(control | DS3231_CTRL_BBSQW);   /* 电池供电时也输出 */
    }

    if (hal_i2c_dev_write_reg(&handle->i2c, DS3231_REG_CONTROL, &control, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/*
 * 检查并清除 OSF 停振标志：*was_stopped 输出调用前是否已停振，
 * 若置位则写回清除，提示调用方时间可能不可信。
 * handle：驱动句柄；was_stopped：输出 1 表示曾停振，0 表示正常。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ds3231_clear_oscillator_flag(ds3231_handle_t *handle, uint8_t *was_stopped)
{
    uint8_t status = 0U;

    if (handle == NULL || was_stopped == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, DS3231_REG_STATUS, &status, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    *was_stopped = ((status & DS3231_STATUS_OSF) != 0U) ? 1U : 0U;
    if (*was_stopped != 0U) {
        status = (uint8_t)(status & (uint8_t)~DS3231_STATUS_OSF);
        if (hal_i2c_dev_write_reg(&handle->i2c, DS3231_REG_STATUS, &status, 1U) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }
    return HAL_OK;
}
