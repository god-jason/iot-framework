#include "qmc5883l.h"
#include "qmc5883l_register.h"
#include "ros.h"
#include "common.h"
#include <math.h>

/* 灵敏度表：索引与 qmc5883l_range_t（即 CTRL1.RNG 编码）一致 */
static const float s_lsb_per_gauss[QMC5883L_RANGE_COUNT] = {
    QMC5883L_LSB_PER_GAUSS_2G,
    QMC5883L_LSB_PER_GAUSS_8G
};

/* 写单个寄存器，直接返回 HAL 层错误码。 */
static int qmc5883l_write_reg(qmc5883l_handle_t *handle, uint8_t reg, uint8_t value)
{
    return (int)hal_i2c_dev_write_reg(&handle->i2c, reg, &value, 1U);
}

/* 连续读多个寄存器，直接返回 HAL 层错误码。 */
static int qmc5883l_read_regs(qmc5883l_handle_t *handle, uint8_t reg, uint8_t *buf, size_t len)
{
    return (int)hal_i2c_dev_read_reg(&handle->i2c, reg, buf, len);
}

/* 按当前量程更新灵敏度：uT/LSB = (1 / LSB_per_Gauss) * 100。
 * 需先保证 handle->range 有效。
 */
static void qmc5883l_update_sensitivity(qmc5883l_handle_t *handle)
{
    handle->ut_per_lsb = QMC5883L_UT_PER_GAUSS / s_lsb_per_gauss[handle->range];
}

/* 写 CTRL1 并回读：QMC5883L 没有可靠的 WHO_AM_I，用回读证明写通路可用 */
/* 写 CTRL1 并回读比对，用于确认写通路可用。
 * 回读不一致返回 HAL_HW_ERROR（该芯片无可靠的 WHO_AM_I）。
 */
static int qmc5883l_write_ctrl1(qmc5883l_handle_t *handle, uint8_t value)
{
    uint8_t check = 0U;
    int ret;

    ret = qmc5883l_write_reg(handle, QMC5883L_REG_CTRL1, value);
    if (ret != HAL_OK) {
        return ret;
    }
    ret = qmc5883l_read_regs(handle, QMC5883L_REG_CTRL1, &check, 1U);
    if (ret != HAL_OK) {
        return ret;
    }
    if (check != value) {
        LOG_ERROR("qmc5883l", "ctrl1 readback 0x%02X != 0x%02X",
              (unsigned)check, (unsigned)value);
        return (int)HAL_HW_ERROR;
    }
    return HAL_OK;
}

/* 软复位并重新下发配置：
 * CTRL2.SOFT_RST 复位全部寄存器 -> 等待 RESET_DELAY_MS
 * -> 写 SET/RESET 周期寄存器 -> 按 handle->ctrl1 恢复 CTRL1。
 * 前提：句柄已绑定 I2C；返回 HAL 错误码。
 */
int qmc5883l_soft_reset(qmc5883l_handle_t *handle)
{
    int ret;

    if (handle == NULL || handle->i2c.handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    /* CTRL2.SOFT_RST 复位全部寄存器，复位后必须重新下发配置 */
    ret = qmc5883l_write_reg(handle, QMC5883L_REG_CTRL2, QMC5883L_CTRL2_SOFT_RST);
    ros_sleep_ms(QMC5883L_RESET_DELAY_MS);
    if (ret != HAL_OK) {
        return ret;
    }

    ret = qmc5883l_write_reg(handle, QMC5883L_REG_SET_RESET, QMC5883L_SET_RESET_PERIOD);
    if (ret != HAL_OK) {
        return ret;
    }
    return qmc5883l_write_ctrl1(handle, handle->ctrl1);
}

/* 设置量程（CTRL1.RNG）：2G/8G，同时更新灵敏度；
 * 量程未变化时只更新软件状态，不再写寄存器。
 * 返回 HAL_INVALID_PARAM/HAL_HW_ERROR/HAL_IO_ERROR/HAL_OK。
 */
int qmc5883l_set_range(qmc5883l_handle_t *handle, qmc5883l_range_e range)
{
    uint8_t old_ctrl1;
    uint8_t value;
    int ret;

    if (handle == NULL || !handle->initialized ||
        (unsigned)range >= (unsigned)QMC5883L_RANGE_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }

    old_ctrl1 = handle->ctrl1;
    value = (uint8_t)((old_ctrl1 & (uint8_t)~QMC5883L_CTRL1_RNG_MASK) |
                      (uint8_t)((unsigned)range << QMC5883L_CTRL1_RNG_SHIFT));
    if (value == old_ctrl1) {
        handle->range = range;
        qmc5883l_update_sensitivity(handle);
        return HAL_OK;
    }

    ret = qmc5883l_write_ctrl1(handle, value);
    if (ret != HAL_OK) {
        return ret;
    }

    handle->ctrl1 = value;
    handle->range = range;
    qmc5883l_update_sensitivity(handle);
    return HAL_OK;
}

/* 读取 STATUS 寄存器：bit0=DRDY 数据就绪，bit1=OVL 溢出。 */
int qmc5883l_get_status(qmc5883l_handle_t *handle, uint8_t *status)
{
    if (handle == NULL || status == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return qmc5883l_read_regs(handle, QMC5883L_REG_STATUS, status, 1U);
}

/* 初始化 QMC5883L（I2C 默认地址 0x0D）。
 * 默认 8G 量程、连续测量模式；流程：探测 -> 软复位并下发 CTRL1
 * -> 读 ChipID 仅作参考（不一致只告警）-> 等待 START_DELAY_MS 首帧就绪。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_IO_ERROR/HAL_HW_ERROR/HAL_OK。
 */
int qmc5883l_init(qmc5883l_handle_t *handle, hal_i2c_t *i2c, uint16_t address)
{
    uint8_t id = 0U;
    int ret;

    if (handle == NULL || i2c == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : QMC5883L_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->range = QMC5883L_RANGE_8G;
    handle->ctrl1 = QMC5883L_CTRL1_DEFAULT;
    handle->initialized = false;
    qmc5883l_update_sensitivity(handle);

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("qmc5883l", "probe failed at 0x%02X", (unsigned)handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    ret = qmc5883l_soft_reset(handle);
    if (ret != HAL_OK) {
        LOG_ERROR("qmc5883l", "config failed at 0x%02X", (unsigned)handle->i2c.address);
        return ret;
    }

    /* 识别寄存器仅作参考，非致命 */
    if (qmc5883l_read_regs(handle, QMC5883L_REG_CHIP_ID, &id, 1U) == HAL_OK &&
        id != QMC5883L_CHIP_ID_VALUE) {
        LOG_WARN("qmc5883l", "chip id 0x%02X (datasheet 0xFF)", (unsigned)id);
    }

    ros_sleep_ms(QMC5883L_START_DELAY_MS);
    handle->initialized = true;
    LOG_INFO("qmc5883l", "init ok at 0x%02X, range=%s",
          (unsigned)handle->i2c.address,
          (handle->range == QMC5883L_RANGE_8G) ? "8G" : "2G");
    return HAL_OK;
}

/* 反初始化：清除 CTRL1 模式位使芯片进入待机，并解除 I2C 绑定。 */
int qmc5883l_deinit(qmc5883l_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized && handle->i2c.handle != NULL) {
        uint8_t standby = (uint8_t)(handle->ctrl1 & (uint8_t)~QMC5883L_CTRL1_MODE_MASK);
        (void)qmc5883l_write_reg(handle, QMC5883L_REG_CTRL1, standby);
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/* 读取三轴原始磁场值：先轮询 STATUS.DRDY 等待转换完成
 * （超时 QMC5883L_DATA_TIMEOUT_MS），再从 DATA_X_LSB 起读 6 字节，
 * 数据为小端。超时返回 HAL_TIMEOUT，总线错误返回 HAL 错误码。
 */
int qmc5883l_read_raw(qmc5883l_handle_t *handle, int16_t xyz[3])
{
    uint8_t data[QMC5883L_DATA_LEN];
    uint8_t status = 0U;
    uint32_t start;
    int ret;

    if (handle == NULL || xyz == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    /* 等一次转换完成：数据手册要求 DRDY 置位后再读 */
    start = hal_tick_get();
    for (;;) {
        ret = qmc5883l_read_regs(handle, QMC5883L_REG_STATUS, &status, 1U);
        if (ret != HAL_OK) {
            return ret;
        }
        if ((status & QMC5883L_STATUS_DRDY) != 0U) {
            break;
        }
        if ((uint32_t)(hal_tick_get() - start) > QMC5883L_DATA_TIMEOUT_MS) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1U);
    }

    ret = qmc5883l_read_regs(handle, QMC5883L_REG_DATA_X_LSB, data, sizeof(data));
    if (ret != HAL_OK) {
        return ret;
    }

    xyz[0] = hal_le16(&data[0]);
    xyz[1] = hal_le16(&data[2]);
    xyz[2] = hal_le16(&data[4]);
    return HAL_OK;
}

/* 读取并换算磁场：mag_ut = raw * ut_per_lsb；
 * 航向角 = atan2(y, x) 转角度并归一化到 0..360（未做倾斜补偿）。
 * 同时回填 DRDY/OVL 状态；状态读取失败时按就绪、无溢出处理。
 * 返回 HAL_INVALID_PARAM 或 read_raw 的错误码。
 */
int qmc5883l_read(qmc5883l_handle_t *handle, qmc5883l_data_t *data)
{
    int16_t xyz[3];
    uint8_t status = 0U;
    int ret;

    if (handle == NULL || data == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = qmc5883l_read_raw(handle, xyz);
    if (ret != HAL_OK) {
        return ret;
    }

    data->mag_ut.x = (float)xyz[0] * handle->ut_per_lsb;
    data->mag_ut.y = (float)xyz[1] * handle->ut_per_lsb;
    data->mag_ut.z = (float)xyz[2] * handle->ut_per_lsb;

    data->heading_deg = atan2f(data->mag_ut.y, data->mag_ut.x) * QMC5883L_RAD_TO_DEG;
    if (data->heading_deg < 0.0f) {
        data->heading_deg += 360.0f;
    }

    if (qmc5883l_read_regs(handle, QMC5883L_REG_STATUS, &status, 1U) == HAL_OK) {
        data->data_ready = ((status & QMC5883L_STATUS_DRDY) != 0U);
        data->overflow = ((status & QMC5883L_STATUS_OVL) != 0U);
    } else {
        data->data_ready = true;
        data->overflow = false;
    }
    return HAL_OK;
}
