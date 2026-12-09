#include "adxl345.h"
#include "adxl345_register.h"
#include "ros.h"
#include "common.h"

/*
 * 初始化 ADXL345 三轴加速度计（I2C 地址默认 0x53）。
 * 流程：读 DEVID 校验器件 → DATA_FORMAT 设为全分辨率并写入量程 →
 * BW_RATE 设为 100Hz → 进入测量模式。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值；
 * range：量程枚举。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR；
 * DEVID 不匹配 HAL_NOT_FOUND。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int adxl345_init(adxl345_handle_t *handle, hal_i2c_t *i2c,
                 uint16_t address, adxl345_range_e range)
{
    uint8_t devid = 0U;
    uint8_t value;

    if (handle == NULL || i2c == NULL || (uint8_t)range > ADXL345_RANGE_16G) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : ADXL345_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->range = range;
    handle->initialized = false;

    if (hal_i2c_dev_read_reg(&handle->i2c, ADXL345_REG_DEVID, &devid, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (devid != ADXL345_DEVID_VALUE) {
        LOG_ERROR("adxl345", "devid mismatch: 0x%02X", devid);
        return (int)HAL_NOT_FOUND;
    }

    /* 全分辨率 + 量程 */
    value = (uint8_t)(ADXL345_FORMAT_FULL_RES | (uint8_t)range);
    if (hal_i2c_dev_write_reg(&handle->i2c, ADXL345_REG_DATA_FORMAT, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 100Hz 输出率 */
    value = ADXL345_BW_RATE_100HZ;
    if (hal_i2c_dev_write_reg(&handle->i2c, ADXL345_REG_BW_RATE, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    if (adxl345_set_measure(handle, true) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("adxl345", "init ok at 0x%02X, range=%d", handle->i2c.address, (int)range);
    return HAL_OK;
}

/*
 * 反初始化 ADXL345：若已初始化则先切到待机，随后解除绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int adxl345_deinit(adxl345_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)adxl345_set_measure(handle, false);
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 切换测量/待机模式：写 POWER_CTL 的 measure 位。
 * handle：驱动句柄；enable：true 测量，false 待机。
 * 返回 HAL_OK 或 HAL_INVALID_PARAM；I2C 写失败透传 HAL_IO_ERROR。
 */
int adxl345_set_measure(adxl345_handle_t *handle, bool enable)
{
    uint8_t value = enable ? ADXL345_POWER_MEASURE : ADXL345_POWER_STANDBY;

    if (handle == NULL || handle->i2c.handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_write_reg(&handle->i2c, ADXL345_REG_POWER_CTL, &value, 1U);
}

/*
 * 读取三轴原始值：从 DATAX0 起连续读 6 字节，每轴为小端有符号 16 位。
 * handle：驱动句柄；xyz：输出数组，顺序为 X/Y/Z。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；I2C 读失败 HAL_IO_ERROR。
 */
int adxl345_read_raw(adxl345_handle_t *handle, int16_t xyz[3])
{
    uint8_t d[6];

    if (handle == NULL || xyz == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, ADXL345_REG_DATAX0, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    xyz[0] = (int16_t)((uint16_t)d[0] | ((uint16_t)d[1] << 8));
    xyz[1] = (int16_t)((uint16_t)d[2] | ((uint16_t)d[3] << 8));
    xyz[2] = (int16_t)((uint16_t)d[4] | ((uint16_t)d[5] << 8));
    return HAL_OK;
}

/*
 * 读取三轴加速度并换算为 g：g = raw * ADXL345_SCALE_G_PER_LSB（全分辨率 3.9mg/LSB）。
 * handle：驱动句柄；accel：输出结构体（x/y/z，单位 g）。
 * 返回 HAL_OK；accel 为空 HAL_INVALID_PARAM，其余错误透传自 adxl345_read_raw()。
 */
int adxl345_read(adxl345_handle_t *handle, adxl345_accel_t *accel)
{
    int16_t xyz[3];
    int ret;

    if (accel == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = adxl345_read_raw(handle, xyz);
    if (ret != HAL_OK) {
        return ret;
    }

    accel->x = (float)xyz[0] * ADXL345_SCALE_G_PER_LSB;
    accel->y = (float)xyz[1] * ADXL345_SCALE_G_PER_LSB;
    accel->z = (float)xyz[2] * ADXL345_SCALE_G_PER_LSB;
    return HAL_OK;
}
