#include "max7219.h"
#include "max7219_register.h"
#include "ros.h"
#include "common.h"

/* 在片选有效窗口内发送一整帧数据（MAX7219 为只写器件，无回读）。
 * handle：驱动句柄；frame：待发送字节流；len：字节数。
 * 返回 HAL_OK 表示 SPI 写成功，否则为 SPI 层错误码。
 */
static int max7219_send_frame(max7219_handle_t *handle, const uint8_t *frame, size_t len)
{
    int ret;

    hal_spi_dev_select(&handle->spi);
    ret = hal_spi_dev_write(&handle->spi, frame, len);
    hal_spi_dev_deselect(&handle->spi);
    return ret;
}

/* 只对级联链中第 index 片写一个寄存器，其余片发送 NOOP(0x00) 占位。
 * MAX7219 级联时数据由近端流向远端，因此下标需按链长反向映射。
 * 返回 HAL_INVALID_PARAM（句柄无效/未初始化/index 越界）或 SPI 错误码。
 */
int max7219_write_index(max7219_handle_t *handle, uint8_t index,
                        uint8_t reg, uint8_t data)
{
    uint8_t frame[MAX7219_DIGIT_COUNT * 2U];
    size_t len;
    uint8_t i;

    if (handle == NULL || !handle->initialized || index >= handle->chain_length) {
        return (int)HAL_INVALID_PARAM;
    }

    len = (size_t)handle->chain_length * 2U;
    for (i = 0U; i < handle->chain_length; i++) {
        uint8_t target = (uint8_t)(handle->chain_length - 1U - i);

        if (target == index) {
            frame[i * 2U] = reg;
            frame[i * 2U + 1U] = data;
        } else {
            frame[i * 2U] = MAX7219_REG_NOOP;
            frame[i * 2U + 1U] = 0x00U;
        }
    }
    return max7219_send_frame(handle, frame, len);
}

/* 向链上每一片写同一寄存器（逐片发送，每片都生效）。
 * 返回首个失败片的错误码；全部成功返回 HAL_OK。
 */
int max7219_write(max7219_handle_t *handle, uint8_t reg, uint8_t data)
{
    uint8_t i;
    int ret;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    for (i = 0U; i < handle->chain_length; i++) {
        ret = max7219_write_index(handle, i, reg, data);
        if (ret != HAL_OK) {
            return ret;
        }
    }
    return HAL_OK;
}

/* 初始化 MAX7219 级联链并写入上电配置序列。
 * spi：SPI 设备；cs：片选 GPIO（0 表示由 SPI 外设内部管理）；
 * chain_length：级联片数，取值 1..8。
 * 配置顺序：退出关断 -> 不译码 -> 亮度 -> 扫描全部 8 位 -> 关闭测试 -> 清屏。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int max7219_init(max7219_handle_t *handle, hal_spi_t *spi, uint16_t cs,
                 uint8_t chain_length)
{
    if (handle == NULL || spi == NULL || chain_length == 0U ||
        chain_length > MAX7219_DIGIT_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->spi.handle = spi;
    handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->chain_length = chain_length;
    handle->initialized = false;

    if (cs != 0U) {
        if (hal_gpio_config_output(cs, HAL_GPIO_HIGH) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }

    handle->initialized = true;

    if (max7219_set_shutdown(handle, false) != HAL_OK ||
        max7219_set_decode_mode(handle, MAX7219_DECODE_NONE) != HAL_OK ||
        max7219_set_intensity(handle, MAX7219_INTENSITY_DEFAULT) != HAL_OK ||
        max7219_set_scan_limit(handle, MAX7219_SCAN_ALL) != HAL_OK ||
        max7219_display_test(handle, false) != HAL_OK ||
        max7219_clear(handle) != HAL_OK) {
        handle->initialized = false;
        LOG_ERROR("max7219", "init sequence failed");
        return (int)HAL_IO_ERROR;
    }

    LOG_INFO("max7219", "init ok, chain=%u", (unsigned)chain_length);
    return HAL_OK;
}

/* 关闭显示并释放驱动状态（进入 shutdown 模式，保留寄存器内容）。 */
int max7219_deinit(max7219_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)max7219_set_shutdown(handle, true);
    }
    handle->initialized = false;
    return HAL_OK;
}

/* 设置全局亮度，有效范围 0..15，超范围自动截断到 15。 */
int max7219_set_intensity(max7219_handle_t *handle, uint8_t intensity)
{
    if (intensity > MAX7219_INTENSITY_MAX) {
        intensity = MAX7219_INTENSITY_MAX;
    }
    return max7219_write(handle, MAX7219_REG_INTENSITY, intensity);
}

/* 设置 BCD 译码模式：按位选择各数字位是否译码（0=不译码，0xFF=全部译码）。 */
int max7219_set_decode_mode(max7219_handle_t *handle, uint8_t mode)
{
    return max7219_write(handle, MAX7219_REG_DECODE_MODE, mode);
}

/* 设置扫描位数：limit 0..7 对应显示 1..8 位，超范围截断为 7。 */
int max7219_set_scan_limit(max7219_handle_t *handle, uint8_t limit)
{
    if (limit > MAX7219_SCAN_ALL) {
        limit = MAX7219_SCAN_ALL;
    }
    return max7219_write(handle, MAX7219_REG_SCAN_LIMIT, limit);
}

/* 进入/退出关断模式：关断时关闭显示但保留寄存器内容。 */
int max7219_set_shutdown(max7219_handle_t *handle, bool shutdown)
{
    return max7219_write(handle, MAX7219_REG_SHUTDOWN,
                         shutdown ? MAX7219_SHUTDOWN_MODE : MAX7219_NORMAL_OPERATION);
}

/* 显示测试模式：使能时强制点亮全部 LED，用于产测/点屏。 */
int max7219_display_test(max7219_handle_t *handle, bool enable)
{
    return max7219_write(handle, MAX7219_REG_DISPLAY_TEST,
                         enable ? 0x01U : MAX7219_TEST_OFF);
}

/* 写某一数字位（digit 0..7）的段码或 BCD 值。 */
int max7219_set_digit(max7219_handle_t *handle, uint8_t digit, uint8_t value)
{
    if (digit >= MAX7219_DIGIT_COUNT) {
        return (int)HAL_INVALID_PARAM;
    }
    return max7219_write(handle, (uint8_t)(MAX7219_REG_DIGIT0 + digit), value);
}

/* 清空 8 个数字位（逐位写 0x00）。 */
int max7219_clear(max7219_handle_t *handle)
{
    uint8_t digit;
    int ret;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    for (digit = 0U; digit < MAX7219_DIGIT_COUNT; digit++) {
        ret = max7219_set_digit(handle, digit, 0x00U);
        if (ret != HAL_OK) {
            return ret;
        }
    }
    return HAL_OK;
}
