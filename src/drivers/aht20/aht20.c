#include "aht20.h"
#include "aht20_register.h"
#include "ros.h"
#include "common.h"

/*
 * 轮询 AHT20 状态寄存器（0x71）直到 BUSY 位清零。
 * 超时阈值取 AHT20_MEASURE_DELAY_MS * 3，轮询间隔 1ms。
 * handle：驱动句柄。
 * 返回 HAL_OK；I2C 失败 HAL_IO_ERROR；超时 HAL_TIMEOUT。
 */
static int aht20_wait_ready(aht20_handle_t *handle)
{
    uint32_t start = hal_tick_get();
    uint8_t status = 0U;

    for (;;) {
        if (hal_i2c_dev_read_reg(&handle->i2c, AHT20_CMD_STATUS, &status, 1U) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        if ((status & AHT20_STATUS_BUSY) == 0U) {
            return HAL_OK;
        }
        if ((uint32_t)(hal_tick_get() - start) > AHT20_MEASURE_DELAY_MS * 3U) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1U);
    }
}

/*
 * 初始化 AHT20 温湿度传感器（I2C 地址默认 0x38）。
 * 流程：上电等待 40ms → 发软复位 0xBA（部分模组不支持，失败仅告警）→ 等待就绪 →
 * 检查 CALIBRATED 位，未校准时发 0xBE + 0x08 0x00 校准。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；就绪等待失败 HAL_NOT_READY；
 * I2C 失败 HAL_IO_ERROR。
 */
int aht20_init(aht20_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t status = 0U;
    uint8_t calibrate[2] = { 0x08U, 0x00U };
    uint8_t reset = AHT20_CMD_SOFT_RESET;
    int ret;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : AHT20_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->initialized = false;

    ros_sleep_ms(AHT20_POWER_ON_DELAY_MS);

    /* 软复位，部分模组不支持，失败不视为致命 */
    ret = hal_i2c_dev_write(&handle->i2c, &reset, 1U);
    if (ret != HAL_OK) {
        LOG_WARN("aht20", "soft reset failed: %d", ret);
    }
    ros_sleep_ms(AHT20_RESET_DELAY_MS);

    if (aht20_wait_ready(handle) != HAL_OK) {
        LOG_ERROR("aht20", "device not ready");
        return (int)HAL_NOT_READY;
    }

    /* 读取状态并检查是否已校准 */
    if (hal_i2c_dev_read_reg(&handle->i2c, AHT20_CMD_STATUS, &status, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if ((status & AHT20_STATUS_CALIBRATED) == 0U) {
        uint8_t cmd = AHT20_CMD_CALIBRATE;

        if (hal_i2c_dev_write(&handle->i2c, &cmd, 1U) != HAL_OK ||
            hal_i2c_dev_write(&handle->i2c, calibrate, sizeof(calibrate)) != HAL_OK) {
            LOG_ERROR("aht20", "calibrate failed");
            return (int)HAL_IO_ERROR;
        }
        ros_sleep_ms(AHT20_CALIBRATE_DELAY_MS);
    }

    handle->initialized = true;
    LOG_INFO("aht20", "init ok, status=0x%02X", status);
    return HAL_OK;
}

/*
 * 反初始化 AHT20：清除初始化标志并解除 I2C 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int aht20_deinit(aht20_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 读取状态字节（0x71）：BUSY(bit7)、CALIBRATED(bit3)。
 * handle：驱动句柄；status：输出状态字节。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int aht20_get_status(aht20_handle_t *handle, uint8_t *status)
{
    if (handle == NULL || status == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_read_reg(&handle->i2c, AHT20_CMD_STATUS, status, 1U);
}

/*
 * 触发一次测量并读取温湿度。
 * 流程：写触发命令 0xAC 0x33 0x00 → 等待 80ms → 再次确认就绪 → 读 7 字节。
 * 数据格式：data[0] 为状态，data[1..6] 为 20 位湿度 + 20 位温度原始值。
 * 换算：湿度 = raw / 2^20 * 100 %RH；温度 = raw / 2^20 * 200 - 50 ℃。
 * handle：驱动句柄；temperature/humidity：输出指针，可任选一个为 NULL。
 * 返回 HAL_OK；两者均空 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR；
 * 就绪等待超时 HAL_TIMEOUT；读完仍 BUSY 返回 HAL_BUSY。
 */
int aht20_read(aht20_handle_t *handle, float *temperature, float *humidity)
{
    uint8_t cmd[3] = { AHT20_CMD_TRIGGER, 0x33U, 0x00U };
    uint8_t data[7];
    uint32_t raw_humidity;
    uint32_t raw_temperature;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (temperature == NULL && humidity == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_write(&handle->i2c, cmd, sizeof(cmd)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    ros_sleep_ms(AHT20_MEASURE_DELAY_MS);

    if (aht20_wait_ready(handle) != HAL_OK) {
        return (int)HAL_TIMEOUT;
    }

    if (hal_i2c_dev_read(&handle->i2c, data, sizeof(data)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* data[0] 为状态，data[1..6] 为湿度/温度原始值 */
    if ((data[0] & AHT20_STATUS_BUSY) != 0U) {
        return (int)HAL_BUSY;
    }

    raw_humidity = ((uint32_t)data[1] << 12) |
                   ((uint32_t)data[2] << 4) |
                   ((uint32_t)data[3] >> 4);
    raw_temperature = ((uint32_t)(data[3] & 0x0FU) << 16) |
                      ((uint32_t)data[4] << 8) |
                      (uint32_t)data[5];

    if (humidity != NULL) {
        *humidity = (float)raw_humidity * 100.0f / AHT20_DATA_SCALE;
    }
    if (temperature != NULL) {
        *temperature = (float)raw_temperature * 200.0f / AHT20_DATA_SCALE - 50.0f;
    }
    return HAL_OK;
}
