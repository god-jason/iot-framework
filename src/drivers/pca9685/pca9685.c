#include "pca9685.h"
#include "pca9685_register.h"
#include "ros.h"
#include "common.h"

/* 写单个寄存器，返回 HAL_OK 或 HAL_IO_ERROR。 */
static int pca9685_write_reg(pca9685_handle_t *handle, uint8_t reg, uint8_t value)
{
    return (hal_i2c_dev_write_reg(&handle->i2c, reg, &value, 1U) == HAL_OK)
               ? HAL_OK : (int)HAL_IO_ERROR;
}

/* 读单个寄存器，返回 HAL_OK 或 HAL_IO_ERROR。 */
static int pca9685_read_reg(pca9685_handle_t *handle, uint8_t reg, uint8_t *value)
{
    return (hal_i2c_dev_read_reg(&handle->i2c, reg, value, 1U) == HAL_OK)
               ? HAL_OK : (int)HAL_IO_ERROR;
}

/* 计算通道寄存器基址：每个通道占 4 个寄存器
 * （LEDn_ON_L/H、LEDn_OFF_L/H），通道 0 起始于 LED0_ON_L。
 */
static uint8_t pca9685_channel_reg(uint8_t channel)
{
    return (uint8_t)(PCA9685_REG_LED0_ON_L + 4U * channel);
}

/* ON/OFF 计数值打包为 4 字节，配合地址自动递增写入 */
/* ON/OFF 计数值打包为 4 字节（小端，ON_L/ON_H/OFF_L/OFF_H），
 * 配合地址自动递增可一次写入整个通道。高 4 位为 FULL 标志位。
 */
static void pca9685_pack(uint8_t *buf, uint16_t on, uint16_t off)
{
    buf[0] = (uint8_t)(on & 0xFFU);
    buf[1] = (uint8_t)((on >> 8) & PCA9685_CNT_MASK);
    buf[2] = (uint8_t)(off & 0xFFU);
    buf[3] = (uint8_t)((off >> 8) & PCA9685_CNT_MASK);
}

/* 初始化 PCA9685（I2C 默认地址 0x40，可用 A0..A5 扩展到 0x7F）。
 * 流程：探测器件 -> MODE1 唤醒并开地址自增、清 RESTART -> 回读校验 AI 位
 * -> MODE2 设为推挽输出 -> 按当前 PRESCALE 反算实际频率。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_IO_ERROR/HAL_OK。
 */
int pca9685_init(pca9685_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t mode1 = 0U;
    uint8_t prescale = 0U;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : PCA9685_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->frequency = PCA9685_DEFAULT_FREQ_HZ;
    handle->initialized = false;

    if (handle->i2c.address > PCA9685_ADDRESS_MAX) {
        return (int)HAL_INVALID_PARAM;
    }

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("pca9685", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    /* 唤醒并打开地址自动递增，清除 RESTART */
    if (pca9685_write_reg(handle, PCA9685_REG_MODE1, PCA9685_MODE1_DEFAULT) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    ros_sleep_ms(PCA9685_WAKE_DELAY_MS);

    if (pca9685_read_reg(handle, PCA9685_REG_MODE1, &mode1) != HAL_OK) {
        return (int)HAL_NOT_FOUND;
    }
    if ((mode1 & PCA9685_MODE1_AI) == 0U) {
        LOG_ERROR("pca9685", "MODE1 readback 0x%02X invalid", (unsigned)mode1);
        return (int)HAL_NOT_FOUND;
    }

    /* 推挽输出（如需开漏驱动 LED 可改为 MODE2_OUTDRV=0） */
    if (pca9685_write_reg(handle, PCA9685_REG_MODE2, PCA9685_MODE2_DEFAULT) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* 按实际 prescale 换算当前频率 */
    if (pca9685_read_reg(handle, PCA9685_REG_PRESCALE, &prescale) == HAL_OK) {
        handle->frequency = (float)PCA9685_OSC_HZ /
                            ((float)PCA9685_RESOLUTION * (float)(prescale + 1U));
    }

    handle->initialized = true;
    LOG_INFO("pca9685", "init ok at 0x%02X, %.1f Hz",
          handle->i2c.address, (float)handle->frequency);
    return HAL_OK;
}

/* 反初始化：写 ALL_LED_OFF_H 的全关位使所有通道输出恒低，并解除 I2C 绑定。 */
int pca9685_deinit(pca9685_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)pca9685_write_reg(handle, PCA9685_REG_ALL_LED_OFF_H, PCA9685_FULL_BIT);
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/* 设置 PWM 频率，有效范围 24..1526Hz。
 * 换算：prescale = round(OSC / (4096 * freq)) - 1，并限制在 1..255。
 * PRESCALE 只能在 SLEEP 状态下写入，流程为：进 SLEEP -> 写 PRESCALE -> 唤醒，
 * 两次状态切换后分别等待 SLEEP_DELAY_MS / WAKE_DELAY_MS。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int pca9685_set_pwm_freq(pca9685_handle_t *handle, float freq_hz)
{
    uint8_t mode1 = 0U;
    uint8_t prescale;
    uint32_t scaler;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (freq_hz < 24.0f || freq_hz > 1526.0f) {
        return (int)HAL_INVALID_PARAM;
    }

    scaler = (uint32_t)(((float)PCA9685_OSC_HZ /
                         ((float)PCA9685_RESOLUTION * freq_hz)) + 0.5f);
    if (scaler < (uint32_t)PCA9685_PRESCALE_MIN) {
        scaler = (uint32_t)PCA9685_PRESCALE_MIN;
    }
    if (scaler > (uint32_t)PCA9685_PRESCALE_MAX) {
        scaler = (uint32_t)PCA9685_PRESCALE_MAX;
    }
    prescale = (uint8_t)(scaler - 1U);

    if (pca9685_read_reg(handle, PCA9685_REG_MODE1, &mode1) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    /* PRESCALE 只能在 SLEEP 状态下写入 */
    if (pca9685_write_reg(handle, PCA9685_REG_MODE1,
                          (uint8_t)((mode1 & (uint8_t)~PCA9685_MODE1_RESTART) |
                                    PCA9685_MODE1_SLEEP)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    ros_sleep_ms(PCA9685_SLEEP_DELAY_MS);

    if (pca9685_write_reg(handle, PCA9685_REG_PRESCALE, prescale) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    if (pca9685_write_reg(handle, PCA9685_REG_MODE1,
                          (uint8_t)(mode1 & (uint8_t)~PCA9685_MODE1_SLEEP)) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    ros_sleep_ms(PCA9685_WAKE_DELAY_MS);

    handle->frequency = (float)PCA9685_OSC_HZ /
                        ((float)PCA9685_RESOLUTION * (float)(prescale + 1U));
    return HAL_OK;
}

/* 设置指定通道的 ON/OFF 计数（12 位，0..4095），通道范围 0..15。
 * 计数超出满量程返回 HAL_INVALID_PARAM；I2C 写失败返回 HAL_IO_ERROR。
 */
int pca9685_set_pwm(pca9685_handle_t *handle, uint8_t channel, uint16_t on, uint16_t off)
{
    uint8_t buf[4];

    if (handle == NULL || !handle->initialized || channel >= PCA9685_CHANNEL_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }
    if (on > PCA9685_FULL_SCALE || off > PCA9685_FULL_SCALE) {
        return (int)HAL_INVALID_PARAM;
    }

    pca9685_pack(buf, on, off);
    if (hal_i2c_dev_write_reg(&handle->i2c, pca9685_channel_reg(channel), buf, 4U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/* 设置通道常亮/取消常亮：操作 LEDn_OFF_H 的 FULL 位，
 * 置 1 时该通道输出恒高（100% 占空比）。
 */
int pca9685_set_full_on(pca9685_handle_t *handle, uint8_t channel, bool full_on)
{
    uint8_t reg;
    uint8_t value;

    if (handle == NULL || !handle->initialized || channel >= PCA9685_CHANNEL_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }

    reg = (uint8_t)(pca9685_channel_reg(channel) + 3U);   /* LEDn_OFF_H */
    value = full_on ? (uint8_t)PCA9685_FULL_BIT : 0x00U;
    return pca9685_write_reg(handle, reg, value);
}

/* 按占空比设置通道输出，duty 取 0.0..1.0。
 * duty<=0 输出恒低；duty>=1 走 FULL 位输出恒高；
 * 中间值换算为 OFF 计数 = duty * 4096。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int pca9685_set_duty(pca9685_handle_t *handle, uint8_t channel, float duty)
{
    float code;

    if (handle == NULL || !handle->initialized || channel >= PCA9685_CHANNEL_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }
    if (duty <= 0.0f) {
        return pca9685_set_pwm(handle, channel, 0U, 0U);
    }
    if (duty >= 1.0f) {
        int ret = pca9685_set_pwm(handle, channel, 0U, 0U);

        if (ret != HAL_OK) {
            return ret;
        }
        return pca9685_set_full_on(handle, channel, true);
    }

    code = duty * (float)PCA9685_RESOLUTION;
    if (code > (float)PCA9685_FULL_SCALE) {
        code = (float)PCA9685_FULL_SCALE;
    }
    return pca9685_set_pwm(handle, channel, 0U, (uint16_t)code);
}

/* 同时设置全部通道的 ON/OFF 计数（写 ALL_LED_ON_L 起 4 字节）。 */
int pca9685_set_all(pca9685_handle_t *handle, uint16_t on, uint16_t off)
{
    uint8_t buf[4];

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (on > PCA9685_FULL_SCALE || off > PCA9685_FULL_SCALE) {
        return (int)HAL_INVALID_PARAM;
    }

    pca9685_pack(buf, on, off);
    if (hal_i2c_dev_write_reg(&handle->i2c, PCA9685_REG_ALL_LED_ON_L, buf, 4U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/* 全局输出使能：写 ALL_LED_OFF_H 的 FULL 位，enable=false 时所有通道恒低。 */
int pca9685_enable_output(pca9685_handle_t *handle, bool enable)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    /* 全关位：1 时所有通道输出恒低 */
    return pca9685_write_reg(handle, PCA9685_REG_ALL_LED_OFF_H,
                             enable ? 0x00U : (uint8_t)PCA9685_FULL_BIT);
}


