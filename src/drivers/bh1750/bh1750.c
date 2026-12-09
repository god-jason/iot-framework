#include "bh1750.h"
#include "bh1750_register.h"
#include "ros.h"
#include "common.h"

/*
 * 把模式枚举映射为 BH1750 操作码（连续/单次、高/低分辨率）。
 * mode：模式枚举；未知模式回退为连续高分辨率（0x10）。
 * 返回对应操作码。
 */
static uint8_t bh1750_mode_command(bh1750_mode_e mode)
{
    switch (mode) {
    case BH1750_MODE_CONT_HIGH:
        return BH1750_CMD_CONT_H_RES;
    case BH1750_MODE_CONT_HIGH2:
        return BH1750_CMD_CONT_H_RES2;
    case BH1750_MODE_CONT_LOW:
        return BH1750_CMD_CONT_L_RES;
    case BH1750_MODE_ONE_HIGH:
        return BH1750_CMD_ONE_H_RES;
    case BH1750_MODE_ONE_HIGH2:
        return BH1750_CMD_ONE_H_RES2;
    case BH1750_MODE_ONE_LOW:
        return BH1750_CMD_ONE_L_RES;
    default:
        return BH1750_CMD_CONT_H_RES;
    }
}

/*
 * 初始化 BH1750 光照传感器（I2C 地址默认 0x23，ADDR 接高为 0x5C）。
 * 流程：探测器件 → 上电 0x01 → 设置连续高分辨率模式 0x10 → 等待首次转换 180ms。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无应答 HAL_NOT_FOUND；I2C 失败 HAL_IO_ERROR。
 */
int bh1750_init(bh1750_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t cmd;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : BH1750_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->mode = BH1750_MODE_CONT_HIGH;
    handle->initialized = false;

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("bh1750", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    cmd = BH1750_CMD_POWER_ON;
    if (hal_i2c_dev_write(&handle->i2c, &cmd, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    cmd = bh1750_mode_command(handle->mode);
    if (hal_i2c_dev_write(&handle->i2c, &cmd, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    ros_sleep_ms(BH1750_MEASURE_DELAY_MS);

    handle->initialized = true;
    LOG_INFO("bh1750", "init ok at 0x%02X", handle->i2c.address);
    return HAL_OK;
}

/*
 * 反初始化 BH1750：发送掉电命令 0x00（写失败忽略），再解除绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int bh1750_deinit(bh1750_handle_t *handle)
{
    uint8_t cmd = BH1750_CMD_POWER_DOWN;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->i2c.handle != NULL) {
        (void)hal_i2c_dev_write(&handle->i2c, &cmd, 1U);
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 切换测量模式并等待一次转换完成（180ms）。
 * handle：驱动句柄；mode：目标模式。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int bh1750_set_mode(bh1750_handle_t *handle, bh1750_mode_e mode)
{
    uint8_t cmd;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    cmd = bh1750_mode_command(mode);
    if (hal_i2c_dev_write(&handle->i2c, &cmd, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    handle->mode = mode;
    ros_sleep_ms(BH1750_MEASURE_DELAY_MS);
    return HAL_OK;
}

/*
 * 读取原始光照码值（2 字节大端）。
 * 单次模式（ONE_*）每次读取前需重新触发一次转换并等待。
 * handle：驱动句柄；raw：输出原始值。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int bh1750_read_raw(bh1750_handle_t *handle, uint16_t *raw)
{
    uint8_t d[2];

    if (handle == NULL || raw == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    /* 单次模式需要重新触发一次转换 */
    if (handle->mode >= BH1750_MODE_ONE_HIGH) {
        uint8_t cmd = bh1750_mode_command(handle->mode);
        if (hal_i2c_dev_write(&handle->i2c, &cmd, 1U) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        ros_sleep_ms(BH1750_MEASURE_DELAY_MS);
    }

    if (hal_i2c_dev_read(&handle->i2c, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *raw = (uint16_t)(((uint16_t)d[0] << 8) | d[1]);
    return HAL_OK;
}

/*
 * 读取光照度（单位 lx）：lux = raw / 1.2。
 * handle：驱动句柄；lux：输出光照度。
 * 返回 HAL_OK；lux 为空 HAL_INVALID_PARAM，其余错误透传自 bh1750_read_raw()。
 */
int bh1750_read(bh1750_handle_t *handle, float *lux)
{
    uint16_t raw = 0U;
    int ret;

    if (lux == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = bh1750_read_raw(handle, &raw);
    if (ret != HAL_OK) {
        return ret;
    }
    *lux = (float)raw / BH1750_LUX_DIVISOR;
    return HAL_OK;
}
