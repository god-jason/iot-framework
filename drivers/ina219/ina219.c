#include "ina219.h"
#include "ina219_register.h"
#include "ros.h"
#include "common.h"

/*
 * 读取 16 位寄存器（大端：高字节在前）。
 * handle：驱动句柄；reg：寄存器地址；value：输出值。
 * 返回 HAL_OK；I2C 读失败 HAL_IO_ERROR。
 */
static int ina219_read_reg16(ina219_handle_t *handle, uint8_t reg, uint16_t *value)
{
    uint8_t d[2];

    if (hal_i2c_dev_read_reg(&handle->i2c, reg, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *value = (uint16_t)(((uint16_t)d[0] << 8) | d[1]);
    return HAL_OK;
}

/*
 * 写 16 位寄存器（大端）。
 * handle：驱动句柄；reg：寄存器地址；value：待写值。
 * 返回 HAL_OK；I2C 写失败透传 HAL_IO_ERROR。
 */
static int ina219_write_reg16(ina219_handle_t *handle, uint8_t reg, uint16_t value)
{
    uint8_t d[2];

    d[0] = (uint8_t)(value >> 8);
    d[1] = (uint8_t)(value & 0xFFU);
    return hal_i2c_dev_write_reg(&handle->i2c, reg, d, sizeof(d));
}

/*
 * 初始化 INA219 电流/功率监测器（I2C 地址默认 0x40，可 0x40~0x4F）。
 * current_lsb = max_current_a / 32768，power_lsb = 20 * current_lsb；
 * 配置为 16V 总线、320mV 分流、12 位连续转换；
 * 校准值 CAL = 0.04096 / (current_lsb * shunt_ohm)，限制在 1~65535。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值；
 * shunt_ohm：分流电阻（欧姆）；max_current_a：满量程电流（A）。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无应答 HAL_NOT_FOUND；
 * 配置/校准写失败 HAL_IO_ERROR。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int ina219_init(ina219_handle_t *handle, hal_i2c_t *i2c, uint16_t address,
                float shunt_ohm, float max_current_a)
{
    if (handle == NULL || i2c == NULL || shunt_ohm <= 0.0f || max_current_a <= 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : INA219_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->shunt_ohm = shunt_ohm;
    handle->current_lsb_a = max_current_a / 32768.0f;
    handle->power_lsb_w = handle->current_lsb_a * INA219_POWER_LSB_FACTOR;
    handle->initialized = false;

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("ina219", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    if (ina219_write_reg16(handle, INA219_REG_CONFIG,
                           INA219_CONFIG_16V_320MV_12BIT_CONT) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    {
        float cal = INA219_CAL_FACTOR / (handle->current_lsb_a * handle->shunt_ohm);

        if (cal < 1.0f) {
            cal = 1.0f;
        }
        if (cal > 65535.0f) {
            cal = 65535.0f;
        }
        handle->calibration = (uint16_t)cal;
    }

    if (ina219_write_reg16(handle, INA219_REG_CALIBRATION, handle->calibration) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("ina219", "init ok, cal=%u", (unsigned)handle->calibration);
    return HAL_OK;
}

/*
 * 反初始化 INA219：清除初始化标志并解除 I2C 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM。
 */
int ina219_deinit(ina219_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 读取总线电压（V）：寄存器 bit15:3 有效，LSB 为 4mV，
 * 因此 voltage = (raw & 0xFFF8) * 4mV / 8。
 * handle：驱动句柄；voltage：输出电压。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ina219_read_bus_voltage(ina219_handle_t *handle, float *voltage)
{
    uint16_t raw = 0U;

    if (handle == NULL || voltage == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (ina219_read_reg16(handle, INA219_REG_BUS_VOLTAGE, &raw) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 总线电压为 bit15:3，LSB 4mV */
    *voltage = (float)(raw & INA219_BUS_VOLTAGE_MASK) * INA219_BUS_LSB_V / 8.0f;
    return HAL_OK;
}

/*
 * 读取电流（A）：寄存器为有符号 16 位，current = raw * current_lsb。
 * handle：驱动句柄；current：输出电流。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ina219_read_current(ina219_handle_t *handle, float *current)
{
    uint16_t raw = 0U;

    if (handle == NULL || current == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (ina219_read_reg16(handle, INA219_REG_CURRENT, &raw) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *current = (float)(int16_t)raw * handle->current_lsb_a;
    return HAL_OK;
}

/*
 * 读取功率（W）：power = raw * power_lsb_w（power_lsb = 20 * current_lsb）。
 * handle：驱动句柄；power：输出功率。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int ina219_read_power(ina219_handle_t *handle, float *power)
{
    uint16_t raw = 0U;

    if (handle == NULL || power == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (ina219_read_reg16(handle, INA219_REG_POWER, &raw) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *power = (float)raw * handle->power_lsb_w;
    return HAL_OK;
}

/*
 * 一次性读取总线电压、电流与功率，任一失败即返回。
 * handle：驱动句柄；data：输出结构体。
 * 返回 HAL_OK；data 为空 HAL_INVALID_PARAM；其余错误透传。
 */
int ina219_read(ina219_handle_t *handle, ina219_data_t *data)
{
    int ret;

    if (data == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = ina219_read_bus_voltage(handle, &data->bus_voltage);
    if (ret != HAL_OK) {
        return ret;
    }
    ret = ina219_read_current(handle, &data->current);
    if (ret != HAL_OK) {
        return ret;
    }
    return ina219_read_power(handle, &data->power);
}
