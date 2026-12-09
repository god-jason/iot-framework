#include "sht30.h"
#include "sht30_register.h"
#include "ros.h"
#include "common.h"

/* 发送 16 位命令：高字节在前（SHT30 命令字为大端）。
 * 返回 HAL 层错误码。
 */
static int sht30_write_cmd(sht30_handle_t *handle, uint16_t command)
{
    uint8_t buf[2];

    buf[0] = (uint8_t)(command >> 8);
    buf[1] = (uint8_t)(command & 0xFFU);
    return hal_i2c_dev_write(&handle->i2c, buf, sizeof(buf));
}

/* 按当前可重复性选择单次测量命令（高/中/低对应不同转换时间与噪声）。 */
static uint16_t sht30_measure_command(sht30_handle_t *handle)
{
    switch (handle->repeatability) {
    case SHT30_REPEAT_MEDIUM:
        return SHT30_CMD_MEASURE_MEDIUM;
    case SHT30_REPEAT_LOW:
        return SHT30_CMD_MEASURE_LOW;
    case SHT30_REPEAT_HIGH:
    default:
        return SHT30_CMD_MEASURE_HIGH;
    }
}

/* 校验 2 字节数据 + 1 字节 CRC8（poly 0x31，init 0xFF），
 * 返回 HAL_OK 或 HAL_CRC_ERROR。
 */
static int sht30_check_crc(const uint8_t *data, uint8_t crc)
{
    return (hal_crc8(data, 2U, SHT30_CRC_POLY, SHT30_CRC_INIT) == crc) ? HAL_OK
                                                                          : (int)HAL_CRC_ERROR;
}

/* 初始化 SHT30（I2C 默认地址 0x44，ADDR 接 VDD 时为 0x45）。
 * 默认高可重复性、使能 CRC；探测成功后执行软复位。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_OK。
 */
int sht30_init(sht30_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : SHT30_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->repeatability = SHT30_REPEAT_HIGH;
    handle->crc_enabled = true;
    handle->initialized = false;

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("sht30", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    (void)sht30_soft_reset(handle);
    handle->initialized = true;
    LOG_INFO("sht30", "init ok at 0x%02X", handle->i2c.address);
    return HAL_OK;
}

/* 反初始化：清除初始化标志并解除 I2C 绑定。 */
int sht30_deinit(sht30_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/* 软复位（命令 0x30A2），需等待 SHT30_RESET_DELAY_MS 才能再次通信。
 * 前提：句柄已绑定 I2C；返回 HAL_INVALID_PARAM 或 HAL 错误码。
 */
int sht30_soft_reset(sht30_handle_t *handle)
{
    int ret;

    if (handle == NULL || handle->i2c.handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    ret = sht30_write_cmd(handle, SHT30_CMD_SOFT_RESET);
    ros_sleep_ms(SHT30_RESET_DELAY_MS);
    return ret;
}

/* 使能/关闭内置加热器，用于去除结露或自检。 */
int sht30_set_heater(sht30_handle_t *handle, bool enable)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return sht30_write_cmd(handle,
                           enable ? SHT30_CMD_HEATER_ENABLE : SHT30_CMD_HEATER_DISABLE);
}

/* 单次测量并返回 16 位原始值（温度、湿度各 2 字节，大端）。
 * 流程：发测量命令 -> 等待 SHT30_MEASURE_DELAY_MS -> 读 6 字节
 * （温度 2B+CRC、湿度 2B+CRC）-> 校验 CRC。
 * raw_temperature/raw_humidity 可为 NULL。CRC 错误返回 HAL_CRC_ERROR。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_CRC_ERROR/HAL_OK。
 */
int sht30_read_raw(sht30_handle_t *handle, uint16_t *raw_temperature, uint16_t *raw_humidity)
{
    uint8_t data[6];
    int ret;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = sht30_write_cmd(handle, sht30_measure_command(handle));
    if (ret != HAL_OK) {
        return ret;
    }

    ros_sleep_ms(SHT30_MEASURE_DELAY_MS);

    ret = hal_i2c_dev_read(&handle->i2c, data, sizeof(data));
    if (ret != HAL_OK) {
        return ret;
    }

    if (handle->crc_enabled) {
        if (sht30_check_crc(&data[0], data[2]) != HAL_OK ||
            sht30_check_crc(&data[3], data[5]) != HAL_OK) {
            LOG_ERROR("sht30", "crc error");
            return (int)HAL_CRC_ERROR;
        }
    }

    if (raw_temperature != NULL) {
        *raw_temperature = (uint16_t)(((uint16_t)data[0] << 8) | data[1]);
    }
    if (raw_humidity != NULL) {
        *raw_humidity = (uint16_t)(((uint16_t)data[3] << 8) | data[4]);
    }
    return HAL_OK;
}

/* 读取并换算温湿度：
 * T(℃) = -45 + 175 * rawT / 65535；RH(%) = 100 * rawH / 65535，
 * 湿度结果限幅到 100%。返回 HAL_INVALID_PARAM 或 read_raw 的错误码。
 */
int sht30_read(sht30_handle_t *handle, sht30_data_t *data)
{
    uint16_t raw_t = 0U;
    uint16_t raw_h = 0U;
    int ret;

    if (data == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = sht30_read_raw(handle, &raw_t, &raw_h);
    if (ret != HAL_OK) {
        return ret;
    }

    data->temperature = SHT30_TEMP_OFFSET +
                        SHT30_TEMP_SCALE * (float)raw_t / SHT30_RAW_MAX;
    data->humidity = SHT30_HUMIDITY_SCALE * (float)raw_h / SHT30_RAW_MAX;
    if (data->humidity > 100.0f) {
        data->humidity = 100.0f;
    }
    return HAL_OK;
}
