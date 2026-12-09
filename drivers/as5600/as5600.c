#include "as5600.h"
#include "as5600_register.h"
#include "ros.h"
#include "common.h"

/*
 * 读 AS5600 连续寄存器。
 * handle：驱动句柄；reg：起始寄存器地址；buf：输出缓冲；len：读取长度。
 * 返回 HAL_OK；I2C 失败返回 HAL_IO_ERROR。
 */
static int as5600_read_reg(as5600_handle_t *handle, uint8_t reg, uint8_t *buf, size_t len)
{
    return (hal_i2c_dev_read_reg(&handle->i2c, reg, buf, len) == HAL_OK) ? HAL_OK
                                                                          : (int)HAL_IO_ERROR;
}

/*
 * 写 AS5600 连续寄存器。
 * handle：驱动句柄；reg：起始寄存器地址；data：待写数据；len：长度。
 * 返回 HAL_OK；I2C 失败返回 HAL_IO_ERROR。
 */
static int as5600_write_reg(as5600_handle_t *handle, uint8_t reg, const uint8_t *data, size_t len)
{
    return (hal_i2c_dev_write_reg(&handle->i2c, reg, data, len) == HAL_OK) ? HAL_OK
                                                                            : (int)HAL_IO_ERROR;
}

/*
 * 读取 16 位 CONF 寄存器（0x07 高字节 + 0x08 低字节，大端）。
 * handle：驱动句柄；conf：输出配置字。
 * 返回 HAL_OK；conf 为空 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
static int as5600_read_conf(as5600_handle_t *handle, uint16_t *conf)
{
    uint8_t d[2];
    if (conf == NULL) { return (int)HAL_INVALID_PARAM; }
    if (as5600_read_reg(handle, AS5600_REG_CONF_H, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *conf = (uint16_t)(((uint16_t)d[0] << 8) | (uint16_t)d[1]);
    return HAL_OK;
}

/* 读-改-写 16 位 CONF 寄存器 */
static int as5600_update_conf(as5600_handle_t *handle, uint16_t mask, uint16_t value)
{
    uint8_t d[2];
    uint16_t conf;
    int ret = as5600_read_conf(handle, &conf);
    if (ret != HAL_OK) { return ret; }
    conf = (uint16_t)((conf & (uint16_t)~mask) | (value & mask));
    d[0] = (uint8_t)(conf >> 8);
    d[1] = (uint8_t)(conf & 0xFFU);
    if (as5600_write_reg(handle, AS5600_REG_CONF_H, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    handle->conf = conf;
    return HAL_OK;
}

/*
 * 初始化 AS5600 磁编码器（I2C 地址默认 0x36）。
 * 该器件无 WHO_AM_I：先保存 CONF，写入已知慢滤波值并回读校验写通路，随后恢复原配置；
 * 再读取 STATUS 检查磁铁在位（MD）及磁场强弱（MH/ML），异常仅告警。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无应答或回读不符 HAL_NOT_FOUND；
 * I2C 失败 HAL_IO_ERROR。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int as5600_init(as5600_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t status = 0U;
    uint8_t d[2];
    uint16_t conf = 0U;
    uint16_t verify = 0U;
    if (handle == NULL || i2c == NULL) { return (int)HAL_INVALID_PARAM; }
    handle->i2c = (hal_i2c_dev_t){ .handle = i2c, .timeout_ms = HAL_I2C_TIMEOUT_DEFAULT,
                                  .address = (address != 0U) ? address : AS5600_DEFAULT_ADDRESS };
    handle->power_mode = AS5600_POWER_MODE_NOMINAL;
    handle->conf = 0U;
    handle->initialized = false;

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("as5600", "no ack at 0x%02X", (int)handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }
    ros_sleep_ms(AS5600_BOOT_DELAY_MS);

    /* 无 WHO_AM_I：先保存 CONF，写入已知慢滤波设置后回读校验写通路 */
    if (as5600_read_conf(handle, &conf) != HAL_OK) { return (int)HAL_IO_ERROR; }
    d[0] = (uint8_t)(((conf & (uint16_t)~AS5600_CONF_SF_MASK) | AS5600_CONF_VERIFY_VALUE) >> 8);
    d[1] = (uint8_t)(conf & 0xFFU);
    if (as5600_write_reg(handle, AS5600_REG_CONF_H, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (as5600_read_conf(handle, &verify) != HAL_OK ||
        (verify & AS5600_CONF_SF_MASK) != AS5600_CONF_VERIFY_VALUE) {
        LOG_ERROR("as5600", "conf readback 0x%04X mismatch", verify);
        return (int)HAL_NOT_FOUND;
    }
    /* 恢复原始配置 */
    if (as5600_update_conf(handle, 0xFFFFU, conf) != HAL_OK) { return (int)HAL_IO_ERROR; }
    handle->conf = conf;
    handle->power_mode = (as5600_power_mode_e)(conf & AS5600_CONF_PM_MASK);

    if (as5600_read_reg(handle, AS5600_REG_STATUS, &status, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if ((status & AS5600_STATUS_MD) == 0U) {
        LOG_WARN("as5600", "no magnet detected, status=0x%02X", status);
    }
    if ((status & (AS5600_STATUS_MH | AS5600_STATUS_ML)) == (AS5600_STATUS_MH | AS5600_STATUS_ML)) {
        LOG_WARN("as5600", "magnet field out of AGC range, status=0x%02X", status);
    }

    handle->initialized = true;
    LOG_INFO("as5600", "init ok at 0x%02X, conf=0x%04X", (int)handle->i2c.address, conf);
    return HAL_OK;
}

/*
 * 反初始化 AS5600：清除初始化标志并解除 I2C 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int as5600_deinit(as5600_handle_t *handle)
{
    if (handle == NULL) { return (int)HAL_INVALID_PARAM; }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 读取状态寄存器（0x0B）：MD 磁铁在位、MH 磁场过强、ML 磁场过弱。
 * handle：驱动句柄；status：输出状态字节。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int as5600_get_status(as5600_handle_t *handle, uint8_t *status)
{
    if (handle == NULL || status == NULL || !handle->initialized) { return (int)HAL_INVALID_PARAM; }
    return as5600_read_reg(handle, AS5600_REG_STATUS, status, 1U);
}

/*
 * 读取原始角度 RAW_ANGLE（0x0C/0x0D），12 位有效（掩码 0x0FFF）。
 * handle：驱动句柄；raw_angle：输出 0~4095 的原始码值。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int as5600_read_raw(as5600_handle_t *handle, uint16_t *raw_angle)
{
    uint8_t d[2];
    if (handle == NULL || raw_angle == NULL || !handle->initialized) { return (int)HAL_INVALID_PARAM; }
    if (as5600_read_reg(handle, AS5600_REG_RAW_ANGLE_H, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *raw_angle = (uint16_t)((((uint16_t)d[0] << 8) | (uint16_t)d[1]) & 0x0FFFU);
    return HAL_OK;
}

/*
 * 一次性读取状态、原始角度与经过滤波的角度。
 * 连续读 0x0B~0x0F 共 5 字节：STATUS + RAW_ANGLE(2) + ANGLE(2)。
 * 角度换算：angle_deg = angle * 360 / 4096（每码 0.0879°）。
 * handle：驱动句柄；data：输出结构体（角度/角度制/磁铁状态标志）。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int as5600_read(as5600_handle_t *handle, as5600_data_t *data)
{
    uint8_t d[AS5600_ANGLE_BURST_LEN];
    uint8_t status;
    if (handle == NULL || data == NULL || !handle->initialized) { return (int)HAL_INVALID_PARAM; }

    /* 0x0B~0x0F：STATUS, RAW_ANGLE(2), ANGLE(2) 连续寄存器 */
    if (as5600_read_reg(handle, AS5600_REG_STATUS, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    status = d[0];
    data->raw_angle = (uint16_t)((((uint16_t)d[1] << 8) | (uint16_t)d[2]) & 0x0FFFU);
    data->angle = (uint16_t)((((uint16_t)d[3] << 8) | (uint16_t)d[4]) & 0x0FFFU);
    data->angle_deg = (float)data->angle * AS5600_DEG_PER_LSB;
    data->magnet_detected = ((status & AS5600_STATUS_MD) != 0U);
    data->magnet_too_strong = ((status & AS5600_STATUS_MH) != 0U);
    data->magnet_too_weak = ((status & AS5600_STATUS_ML) != 0U);
    return HAL_OK;
}

/*
 * 设置电源模式（CONF 寄存器 PM[1:0]：正常/低功耗 1~3）。
 * handle：驱动句柄；mode：电源模式枚举。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；CONF 读改写失败透传。
 */
int as5600_set_power_mode(as5600_handle_t *handle, as5600_power_mode_e mode)
{
    int ret;
    if (handle == NULL || !handle->initialized ||
        (unsigned)mode > (unsigned)AS5600_POWER_MODE_LPM3) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = as5600_update_conf(handle, AS5600_CONF_PM_MASK,
                             (uint16_t)((uint16_t)mode << AS5600_CONF_PM_SHIFT));
    if (ret == HAL_OK) { handle->power_mode = mode; }
    return ret;
}

/*
 * 设置输出迟滞（CONF 寄存器 HYST[3:2]，取值 0~3，单位 LSB）。
 * handle：驱动句柄；lsb：迟滞档位。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；CONF 读改写失败透传。
 */
int as5600_set_hysteresis(as5600_handle_t *handle, uint8_t lsb)
{
    if (handle == NULL || !handle->initialized || lsb > 3U) { return (int)HAL_INVALID_PARAM; }
    return as5600_update_conf(handle, AS5600_CONF_HYST_MASK,
                              (uint16_t)((uint16_t)lsb << AS5600_CONF_HYST_SHIFT));
}

/*
 * 设置慢滤波强度（CONF 寄存器 SF[9:8]，取值 0~3，数值越大滤波越强）。
 * handle：驱动句柄；filter：滤波档位。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；CONF 读改写失败透传。
 */
int as5600_set_slow_filter(as5600_handle_t *handle, uint8_t filter)
{
    if (handle == NULL || !handle->initialized || filter > 3U) { return (int)HAL_INVALID_PARAM; }
    return as5600_update_conf(handle, AS5600_CONF_SF_MASK,
                              (uint16_t)((uint16_t)filter << AS5600_CONF_SF_SHIFT));
}
