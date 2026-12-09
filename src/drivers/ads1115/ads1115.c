#include "ads1115.h"
#include "ads1115_register.h"
#include "ros.h"
#include "common.h"

/* 各数据速率对应的单次转换时间（ms），用于轮询超时 */
static const uint16_t ads1115_conv_ms[8] = { 125U, 63U, 32U, 16U, 8U, 4U, 3U, 2U };

/* PGA 满量程（mV） */
static const uint16_t ads1115_fs_mv[6] = {
    ADS1115_FS_6V144_MV, ADS1115_FS_4V096_MV, ADS1115_FS_2V048_MV,
    ADS1115_FS_1V024_MV, ADS1115_FS_0V512_MV, ADS1115_FS_0V256_MV
};

/*
 * 写 ADS1115 配置寄存器（0x01），16 位数据按大端拆成两字节。
 * handle：驱动句柄；config：待写入的配置字。
 * 返回 HAL_OK；I2C 写失败返回 HAL_IO_ERROR。
 */
static int ads1115_write_config(ads1115_handle_t *handle, uint16_t config)
{
    uint8_t buf[2];

    buf[0] = (uint8_t)(config >> 8);
    buf[1] = (uint8_t)(config & 0xFFU);
    if (hal_i2c_dev_write_reg(&handle->i2c, ADS1115_REG_CONFIG, buf, 2U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/*
 * 读回配置寄存器（0x01），并把两字节按大端拼成 16 位。
 * handle：驱动句柄；config：输出配置字。
 * 返回 HAL_OK；I2C 读失败返回 HAL_IO_ERROR。
 */
static int ads1115_read_config(ads1115_handle_t *handle, uint16_t *config)
{
    uint8_t buf[2];

    if (hal_i2c_dev_read_reg(&handle->i2c, ADS1115_REG_CONFIG, buf, 2U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *config = (uint16_t)(((uint16_t)buf[0] << 8) | (uint16_t)buf[1]);
    return HAL_OK;
}

/*
 * 组装配置字：MUX（输入选择）、PGA（满量程）、DR（数据速率），并固定为
 * 单次转换模式、关闭比较器；start 为 true 时置 OS 位启动一次转换。
 * handle：驱动句柄，提供 pga/data_rate；mux：输入通道；start：是否启动转换。
 * 返回组装好的 16 位配置字（不访问硬件）。
 */
static uint16_t ads1115_build_config(const ads1115_handle_t *handle,
                                     ads1115_mux_e mux, bool start)
{
    uint16_t config;

    config = (uint16_t)(((uint16_t)mux << ADS1115_CFG_MUX_SHIFT) & ADS1115_CFG_MUX_MASK);
    config |= (uint16_t)(((uint16_t)handle->pga << ADS1115_CFG_PGA_SHIFT) & ADS1115_CFG_PGA_MASK);
    config |= (uint16_t)(((uint16_t)handle->data_rate << ADS1115_CFG_DR_SHIFT) & ADS1115_CFG_DR_MASK);
    config |= (uint16_t)(ADS1115_CFG_MODE_SINGLE | ADS1115_CFG_COMP_QUE_OFF);
    if (start) {
        config |= ADS1115_CFG_OS;
    }
    return config;
}

/*
 * 初始化 ADS1115（I2C 地址默认 0x48，ADDR 引脚可改到 0x49~0x4B）。
 * 流程：探测器件 → 把比较器上下阈值写成无效范围以免 ALERT 误动作 →
 * 写默认配置并回读校验（OS 位为转换状态，不参与比较）。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 表示用默认值。
 * 返回 HAL_OK；参数/地址非法 HAL_INVALID_PARAM；探测不到 HAL_NOT_FOUND；
 * 写配置或 I2C 失败 HAL_IO_ERROR。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int ads1115_init(ads1115_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint16_t written;
    uint16_t readback = 0U;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : ADS1115_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->pga = ADS1115_PGA_2V048;
    handle->data_rate = ADS1115_DR_128;
    handle->initialized = false;

    if (handle->i2c.address > ADS1115_ADDRESS_MAX) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("ads1115", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    /* 比较器阈值置为无效范围，避免 ALERT 引脚误动作；该寄存器只写，忽略写失败 */
    {
        uint8_t lo[2];
        uint8_t hi[2];

        lo[0] = (uint8_t)(ADS1115_LO_THRESH_DEFAULT >> 8);
        lo[1] = (uint8_t)(ADS1115_LO_THRESH_DEFAULT & 0xFFU);
        hi[0] = (uint8_t)(ADS1115_HI_THRESH_DEFAULT >> 8);
        hi[1] = (uint8_t)(ADS1115_HI_THRESH_DEFAULT & 0xFFU);
        (void)hal_i2c_dev_write_reg(&handle->i2c, ADS1115_REG_LO_THRESH, lo, 2U);
        (void)hal_i2c_dev_write_reg(&handle->i2c, ADS1115_REG_HI_THRESH, hi, 2U);
    }

    written = ads1115_build_config(handle, ADS1115_MUX_SINGLE_0, false);
    if (ads1115_write_config(handle, written) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 回读配置校验（OS 位为转换状态，不参与比较） */
    if (ads1115_read_config(handle, &readback) != HAL_OK) {
        return (int)HAL_NOT_FOUND;
    }
    if ((readback & (uint16_t)~ADS1115_CFG_OS) != (written & (uint16_t)~ADS1115_CFG_OS)) {
        LOG_ERROR("ads1115", "config readback mismatch: 0x%04X", (unsigned)readback);
        return (int)HAL_NOT_FOUND;
    }

    handle->initialized = true;
    LOG_INFO("ads1115", "init ok at 0x%02X", handle->i2c.address);
    return HAL_OK;
}

/*
 * 反初始化 ADS1115：清除初始化标志并解除 I2C 绑定（不做硬件关断）。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int ads1115_deinit(ads1115_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 设置 PGA 满量程（0.256V~6.144V），仅记录到句柄，下次转换生效。
 * handle：驱动句柄；pga：PGA 档位枚举。
 * 返回 HAL_OK；句柄未初始化或档位越界返回 HAL_INVALID_PARAM。
 */
int ads1115_set_pga(ads1115_handle_t *handle, ads1115_pga_e pga)
{
    if (handle == NULL || !handle->initialized || (uint16_t)pga > (uint16_t)ADS1115_PGA_0V256) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->pga = pga;
    return HAL_OK;
}

/*
 * 设置数据速率（8SPS~860SPS），影响单次转换时间与轮询超时。
 * handle：驱动句柄；data_rate：数据速率枚举。
 * 返回 HAL_OK；句柄未初始化或档位越界返回 HAL_INVALID_PARAM。
 */
int ads1115_set_data_rate(ads1115_handle_t *handle, ads1115_dr_e data_rate)
{
    if (handle == NULL || !handle->initialized || (uint16_t)data_rate > (uint16_t)ADS1115_DR_860) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->data_rate = data_rate;
    return HAL_OK;
}

/*
 * 执行一次单次转换并读取原始结果（有符号 16 位）。
 * 先写配置置 OS 启动转换，再轮询配置寄存器 OS 位等待完成；
 * 超时阈值 = 当前速率对应的转换时间 + ADS1115_CONV_EXTRA_MS，轮询间隔 1ms。
 * handle：驱动句柄；mux：输入选择；raw：输出转换结果。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；I2C 失败 HAL_IO_ERROR；超时 HAL_TIMEOUT。
 */
int ads1115_read_raw(ads1115_handle_t *handle, ads1115_mux_e mux, int16_t *raw)
{
    uint16_t config;
    uint32_t start;
    uint32_t timeout_ms;
    uint8_t buf[2];

    if (handle == NULL || raw == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if ((uint16_t)mux > (uint16_t)ADS1115_MUX_SINGLE_3) {
        return (int)HAL_INVALID_PARAM;
    }

    config = ads1115_build_config(handle, mux, true);
    if (ads1115_write_config(handle, config) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    timeout_ms = (uint32_t)ads1115_conv_ms[handle->data_rate] + ADS1115_CONV_EXTRA_MS;
    start = hal_tick_get();
    for (;;) {
        if (ads1115_read_config(handle, &config) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        if ((config & ADS1115_CFG_OS) != 0U) {
            break;   /* 转换完成，OS 自动置 1 */
        }
        if ((uint32_t)(hal_tick_get() - start) > timeout_ms) {
            LOG_ERROR("ads1115", "conversion timeout");
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1U);
    }

    if (hal_i2c_dev_read_reg(&handle->i2c, ADS1115_REG_CONVERSION, buf, 2U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    *raw = hal_be16(buf);
    return HAL_OK;
}

/*
 * 以单端方式读取指定通道电压。
 * 换算公式：volts = raw * FS_mV / 32768 / 1000，FS 由当前 PGA 档位决定。
 * handle：驱动句柄；channel：通道号 0~3；volts：输出电压（V）。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM，其余错误透传自 ads1115_read_raw()。
 */
int ads1115_read_voltage(ads1115_handle_t *handle, uint8_t channel, float *volts)
{
    int16_t raw = 0;
    int ret;

    if (handle == NULL || volts == NULL || !handle->initialized || channel > 3U) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = ads1115_read_raw(handle, (ads1115_mux_e)((uint16_t)ADS1115_MUX_SINGLE_0 + channel), &raw);
    if (ret != HAL_OK) {
        return ret;
    }
    *volts = (float)raw * (float)ads1115_fs_mv[handle->pga] / 32768.0f / 1000.0f;
    return HAL_OK;
}

/*
 * 顺序读取 0~3 单端通道的原始值（count 个），任一通道失败即返回。
 * handle：驱动句柄；values：输出数组，长度至少为 count；count：通道数 1~4。
 * 返回 HAL_OK 或 HAL_INVALID_PARAM，以及 ads1115_read_raw() 的错误码。
 */
int ads1115_read(ads1115_handle_t *handle, int16_t *values, size_t count)
{
    size_t i;

    if (handle == NULL || values == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (count == 0U || count > 4U) {
        return (int)HAL_INVALID_PARAM;
    }

    for (i = 0U; i < count; i++) {
        int ret = ads1115_read_raw(handle,
                                   (ads1115_mux_e)((uint16_t)ADS1115_MUX_SINGLE_0 + i),
                                   &values[i]);
        if (ret != HAL_OK) {
            return ret;
        }
    }
    return HAL_OK;
}
