#include "bme280.h"
#include "bme280_register.h"
#include "ros.h"
#include "common.h"

/* 12 位补码符号扩展（H4 / H5 在寄存器中只占 12 位） */
static int16_t bme280_sign12(uint16_t value)
{
    if ((value & BME280_SIGN12_MASK) != 0U) {
        return (int16_t)(value | BME280_SIGN12_EXT);
    }
    return (int16_t)value;
}

/*
 * 读取 BME280 出厂校准系数。
 * 0x88 起连续 26 字节：T1/T2/T3、P1..P9、H1；0xE1 起连续 7 字节：H2..H6。
 * H4/H5 在寄存器中只有 12 位，需调用 bme280_sign12() 做符号扩展。
 * handle：驱动句柄，结果写入 handle->calib。
 * 返回 HAL_OK；I2C 读失败 HAL_IO_ERROR。
 */
static int bme280_read_calib(bme280_handle_t *handle)
{
    uint8_t tp[BME280_CALIB_DATA_SIZE];
    uint8_t h[BME280_CALIB_HUM_SIZE];
    bme280_calib_t *c = &handle->calib;

    if (hal_i2c_dev_read_reg(&handle->i2c, BME280_REG_CALIB_00, tp, sizeof(tp)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (hal_i2c_dev_read_reg(&handle->i2c, BME280_REG_CALIB_HUM, h, sizeof(h)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 0x88..0xA1：T1(u16) T2(i16) T3(i16) P1(u16) P2..P9(i16)，小端 */
    c->t1 = (uint16_t)hal_le16(&tp[0]);
    c->t2 = hal_le16(&tp[2]);
    c->t3 = hal_le16(&tp[4]);
    c->p1 = (uint16_t)hal_le16(&tp[6]);
    c->p2 = hal_le16(&tp[8]);
    c->p3 = hal_le16(&tp[10]);
    c->p4 = hal_le16(&tp[12]);
    c->p5 = hal_le16(&tp[14]);
    c->p6 = hal_le16(&tp[16]);
    c->p7 = hal_le16(&tp[18]);
    c->p8 = hal_le16(&tp[20]);
    c->p9 = hal_le16(&tp[22]);
    c->h1 = tp[24];

    /* 0xE1..0xE7：H2(u16, 0xE1 为低字节) H3(u8) H4(12 位) H5(12 位) H6(i8) */
    c->h2 = (int16_t)(((uint16_t)h[1] << 8) | (uint16_t)h[0]);
    c->h3 = h[2];
    c->h4 = bme280_sign12((uint16_t)(((uint16_t)h[3] << 4) | ((uint16_t)h[4] & 0x0FU)));
    c->h5 = bme280_sign12((uint16_t)(((uint16_t)h[5] << 4) | ((uint16_t)h[4] >> 4)));
    c->h6 = (int8_t)h[6];

    return HAL_OK;
}

/* 温度补偿：返回 0.01 ℃，同时保存 t_fine */
static int32_t bme280_compensate_temperature(bme280_handle_t *handle, int32_t adc_t)
{
    const bme280_calib_t *c = &handle->calib;
    int32_t var1;
    int32_t var2;
    int32_t t1 = (int32_t)c->t1;
    int32_t t2 = (int32_t)c->t2;
    int32_t t3 = (int32_t)c->t3;

    var1 = ((((adc_t >> 3) - (t1 << 1))) * t2) >> 11;
    var2 = (((((adc_t >> 4) - t1) * ((adc_t >> 4) - t1)) >> 12) * t3) >> 14;
    handle->t_fine = var1 + var2;

    return (handle->t_fine * 5 + 128) >> 8;
}

/* 压力补偿：返回 Pa，0 表示补偿失败 */
static uint32_t bme280_compensate_pressure(bme280_handle_t *handle, int32_t adc_p)
{
    const bme280_calib_t *c = &handle->calib;
    int32_t v1;
    int32_t v2;
    int64_t p;
    int64_t fine;

    v1 = ((int32_t)handle->t_fine >> 1) - 64000;
    v2 = (((v1 >> 2) * (v1 >> 2)) >> 11) * (int32_t)c->p6;
    v2 = v2 + ((v1 * (int32_t)c->p5) << 1);
    v2 = (v2 >> 2) + (((int32_t)c->p4) << 16);
    v1 = ((((int32_t)c->p3 * (((v1 >> 2) * (v1 >> 2)) >> 13)) >> 3) +
          ((((int32_t)c->p2) * v1) >> 1)) >> 18;
    v1 = (int32_t)((((int64_t)32768 + (int64_t)v1) * (int64_t)c->p1) >> 15);
    if (v1 == 0) {
        return 0U;
    }

    /* 一阶结果：p = ((2^20 - adc_p) - var2/2^12) * 6250 / var1，单位 Pa */
    p = (((int64_t)1048576 - (int64_t)adc_p) - ((int64_t)v2 >> 12));
    if (p <= 0) {
        return 0U;
    }
    p = (p * 6250) / (int64_t)v1;

    /* 二阶修正：p9*p^2/2^31 + p8*p/2^15 + p7，整体再除以 16 */
    fine = ((int64_t)c->p9 * p * p) / 2147483648LL;
    fine += ((int64_t)c->p8 * p) / 32768LL;
    fine += (int64_t)c->p7;
    p = p + (fine / 16);

    if (p <= 0) {
        return 0U;
    }
    return (uint32_t)p;
}

/* 湿度补偿：datasheet 参考算法（单精度实现），返回 %RH */
static float bme280_compensate_humidity(bme280_handle_t *handle, int32_t adc_h)
{
    const bme280_calib_t *c = &handle->calib;
    float var_h;

    var_h = (float)handle->t_fine - 76800.0f;
    var_h = ((float)adc_h - ((float)c->h4 * 64.0f + (float)c->h5 / 16384.0f * var_h)) *
            ((float)c->h2 / 65536.0f *
             (1.0f + (float)c->h6 / 67108864.0f * var_h *
              (1.0f + (float)c->h3 / 67108864.0f * var_h)));
    var_h = var_h * (1.0f - (float)c->h1 * var_h / 524288.0f);

    if (var_h > 100.0f) {
        var_h = 100.0f;
    } else if (var_h < 0.0f) {
        var_h = 0.0f;
    }
    return var_h;
}

/*
 * 初始化 BME280（I2C 地址默认 0x76，SDO 接高为 0x77）。
 * 流程：校验 CHIP_ID(0x60) → 软复位 0xB6 等待 5ms → 读校准系数并检查有效性 →
 * 依次写 ctrl_hum、config、ctrl_meas（ctrl_hum 必须先写，ctrl_meas 才生效）。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值。
 * 返回 HAL_OK；参数非法或校准数据无效 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR；
 * 器件 ID 不符 HAL_NOT_FOUND。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int bme280_init(bme280_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t chip_id = 0U;
    uint8_t value;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : BME280_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->t_fine = 0;
    handle->initialized = false;

    if (bme280_get_chip_id(handle, &chip_id) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (chip_id != BME280_CHIP_ID) {
        LOG_ERROR("bme280", "chip id mismatch: 0x%02X", chip_id);
        return (int)HAL_NOT_FOUND;
    }

    value = BME280_RESET_VALUE;
    (void)hal_i2c_dev_write_reg(&handle->i2c, BME280_REG_RESET, &value, 1U);
    ros_sleep_ms(BME280_RESET_DELAY_MS);

    if (bme280_read_calib(handle) != HAL_OK) {
        LOG_ERROR("bme280", "read calibration failed");
        return (int)HAL_IO_ERROR;
    }
    if (handle->calib.t1 == 0U || handle->calib.p1 == 0U) {
        LOG_ERROR("bme280", "invalid calibration data");
        return (int)HAL_INVALID_PARAM;
    }

    /* ctrl_hum 必须先写，再写 ctrl_meas 才生效 */
    value = BME280_CTRL_HUM_DEFAULT;
    if (hal_i2c_dev_write_reg(&handle->i2c, BME280_REG_CTRL_HUM, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    value = BME280_CONFIG_DEFAULT;
    if (hal_i2c_dev_write_reg(&handle->i2c, BME280_REG_CONFIG, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    value = BME280_CTRL_MEAS_DEFAULT;
    if (hal_i2c_dev_write_reg(&handle->i2c, BME280_REG_CTRL_MEAS, &value, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("bme280", "init ok at 0x%02X", handle->i2c.address);
    return HAL_OK;
}

/*
 * 反初始化 BME280：写 ctrl_meas 进入 sleep 模式（失败忽略），再解除绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int bme280_deinit(bme280_handle_t *handle)
{
    uint8_t value = BME280_MODE_SLEEP;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->i2c.handle != NULL) {
        (void)hal_i2c_dev_write_reg(&handle->i2c, BME280_REG_CTRL_MEAS, &value, 1U);
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 读取芯片 ID 寄存器（0xD0），BME280 固定为 0x60。
 * handle：驱动句柄；chip_id：输出 ID。
 * 返回 HAL_OK；参数非法或未绑定 I2C HAL_INVALID_PARAM；I2C 错误透传。
 */
int bme280_get_chip_id(bme280_handle_t *handle, uint8_t *chip_id)
{
    if (handle == NULL || chip_id == NULL || handle->i2c.handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return hal_i2c_dev_read_reg(&handle->i2c, BME280_REG_CHIP_ID, chip_id, 1U);
}

/*
 * 读取压力和温度的 20 位原始 ADC 值以及湿度的 16 位原始值。
 * 数据寄存器 0xF7 起 8 字节：压力(3) + 温度(3) + 湿度(2)，均为 20/16 位左对齐。
 * handle：驱动句柄；raw_temperature/raw_pressure/raw_humidity：输出指针，可任一为 NULL。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR。
 */
int bme280_read_raw(bme280_handle_t *handle, int32_t *raw_temperature,
                    int32_t *raw_pressure, int32_t *raw_humidity)
{
    uint8_t d[BME280_DATA_SIZE];
    int32_t adc_p;
    int32_t adc_t;
    int32_t adc_h;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (raw_temperature == NULL && raw_pressure == NULL && raw_humidity == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, BME280_REG_DATA, d, sizeof(d)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    adc_p = ((int32_t)d[0] << 12) | ((int32_t)d[1] << 4) | ((int32_t)d[2] >> 4);
    adc_t = ((int32_t)d[3] << 12) | ((int32_t)d[4] << 4) | ((int32_t)d[5] >> 4);
    adc_h = ((int32_t)d[6] << 8) | (int32_t)d[7];

    if (raw_pressure != NULL) {
        *raw_pressure = adc_p;
    }
    if (raw_temperature != NULL) {
        *raw_temperature = adc_t;
    }
    if (raw_humidity != NULL) {
        *raw_humidity = adc_h;
    }
    return HAL_OK;
}

/*
 * 读取并补偿温湿度与气压。
 * 温度必须先算以得到 t_fine，压力和湿度补偿都依赖它；
 * 温度输出 = temp01 / 100 ℃，气压输出 Pa，湿度输出 %RH（已限幅 0~100）。
 * 气压超出 30000~110000Pa 视为异常并返回 HAL_ERROR。
 * handle：驱动句柄；data：输出结构体。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；其它错误透传。
 */
int bme280_read(bme280_handle_t *handle, bme280_data_t *data)
{
    int32_t adc_t = 0;
    int32_t adc_p = 0;
    int32_t adc_h = 0;
    int32_t temp01;
    uint32_t pressure;
    float humidity;
    int ret;

    if (handle == NULL || data == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = bme280_read_raw(handle, &adc_t, &adc_p, &adc_h);
    if (ret != HAL_OK) {
        return ret;
    }

    /* 温度先算（得到 t_fine），压力与湿度都依赖它 */
    temp01 = bme280_compensate_temperature(handle, adc_t);
    pressure = bme280_compensate_pressure(handle, adc_p);
    humidity = bme280_compensate_humidity(handle, adc_h);

    if (pressure < BME280_PRESSURE_MIN_PA || pressure > BME280_PRESSURE_MAX_PA) {
        LOG_WARN("bme280", "pressure out of range: %lu Pa", (unsigned long)pressure);
        return (int)HAL_ERROR;
    }

    data->temperature = (float)temp01 / 100.0f;
    data->pressure = (float)pressure;
    data->humidity = (float)humidity;
    return HAL_OK;
}
