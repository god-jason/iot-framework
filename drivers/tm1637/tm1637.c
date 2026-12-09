#include "tm1637.h"
#include "tm1637_register.h"
#include "ros.h"
#include "common.h"

/* TM1637 总线最高约 250kHz（4us/bit）：原来用 1ms 会让一次刷新耗时上百毫秒 */
static void tm1637_delay(void)
{
    hal_delay_us(5);
}

/* 写 DIO 电平，返回 HAL 层错误码。 */
static int tm1637_dio(tm1637_handle_t *handle, hal_gpio_level_e level)
{
    return hal_gpio_write(handle->config.dio, level);
}

/* 写 CLK 电平，返回 HAL 层错误码。 */
static int tm1637_clk(tm1637_handle_t *handle, hal_gpio_level_e level)
{
    return hal_gpio_write(handle->config.clk, level);
}

/* 起始信号：CLK 高电平期间 DIO 由高变低 */
static int tm1637_start(tm1637_handle_t *handle)
{
    if (tm1637_dio(handle, HAL_GPIO_HIGH) != HAL_OK ||
        tm1637_clk(handle, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    if (tm1637_dio(handle, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    return HAL_OK;
}

/* 停止信号：CLK 高电平期间 DIO 由低变高 */
static int tm1637_stop(tm1637_handle_t *handle)
{
    if (tm1637_clk(handle, HAL_GPIO_LOW) != HAL_OK ||
        tm1637_dio(handle, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    if (tm1637_clk(handle, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    if (tm1637_dio(handle, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    return HAL_OK;
}

/* 写一个字节，低位在前；随后补一个 ACK 时钟（本层不读 ACK 电平） */
static int tm1637_write_byte(tm1637_handle_t *handle, uint8_t value)
{
    uint8_t i;

    for (i = 0U; i < 8U; i++) {
        if (tm1637_clk(handle, HAL_GPIO_LOW) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        tm1637_delay();
        if (tm1637_dio(handle, ((value >> i) & 0x01U) != 0U ? HAL_GPIO_HIGH : HAL_GPIO_LOW) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        tm1637_delay();
        if (tm1637_clk(handle, HAL_GPIO_HIGH) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        tm1637_delay();
    }

    /* 第 9 个时钟：释放 DIO，忽略从机应答 */
    if (tm1637_clk(handle, HAL_GPIO_LOW) != HAL_OK ||
        tm1637_dio(handle, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    if (tm1637_clk(handle, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    tm1637_delay();
    return tm1637_clk(handle, HAL_GPIO_LOW);
}

/* 下发显示开关命令：开启时带上亮度档位（0..7），关闭时不带亮度。 */
static int tm1637_update_display(tm1637_handle_t *handle, bool on)
{
    uint8_t cmd = on
                  ? (uint8_t)(TM1637_CMD_DISPLAY_ON | (handle->config.brightness & TM1637_BRIGHTNESS_MAX))
                  : (uint8_t)TM1637_CMD_DISPLAY_OFF;

    if (tm1637_start(handle) != HAL_OK ||
        tm1637_write_byte(handle, cmd) != HAL_OK ||
        tm1637_stop(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return HAL_OK;
}

/* 初始化 TM1637：配置 CLK/DIO 为输出并置高，校验位数、显存与亮度，
 * 清空显存后以自动地址递增模式写入全 0，并打开显示。
 * 前置条件：config->gram 长度不少于 digits。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int tm1637_init(tm1637_handle_t *handle, const tm1637_config_t *config)
{
    uint8_t i;

    if (handle == NULL || config == NULL || config->gram == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (config->clk == 0U || config->dio == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    if (config->digits == 0U || config->digits > TM1637_DIGITS_MAX ||
        config->gram_len < config->digits) {
        return (int)HAL_INVALID_PARAM;
    }
    if (config->brightness > TM1637_BRIGHTNESS_MAX) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->config = *config;
    handle->initialized = false;

    if (hal_gpio_config_output(config->clk, HAL_GPIO_HIGH) != HAL_OK ||
        hal_gpio_config_output(config->dio, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    for (i = 0U; i < config->digits; i++) {
        handle->config.gram[i] = 0x00U;
    }

    /* 初始化：清显示 + 打开显示 */
    if (tm1637_start(handle) != HAL_OK ||
        tm1637_write_byte(handle, TM1637_CMD_DATA_AUTO) != HAL_OK ||
        tm1637_stop(handle) != HAL_OK) {
        LOG_ERROR("tm1637", "init sequence failed");
        return (int)HAL_IO_ERROR;
    }
    if (tm1637_start(handle) != HAL_OK ||
        tm1637_write_byte(handle, TM1637_CMD_ADDR_BASE) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    for (i = 0U; i < config->digits; i++) {
        if (tm1637_write_byte(handle, 0x00U) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }
    if (tm1637_stop(handle) != HAL_OK ||
        tm1637_update_display(handle, true) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("tm1637", "init ok, digits=%u", (unsigned)config->digits);
    return HAL_OK;
}

/* 反初始化：关闭显示并清除初始化标志。 */
int tm1637_deinit(tm1637_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)tm1637_update_display(handle, false);
    }
    handle->initialized = false;
    return HAL_OK;
}

/* 清空显存并立即刷新到数码管。 */
int tm1637_clear(tm1637_handle_t *handle)
{
    uint8_t i;

    if (handle == NULL || handle->config.gram == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    for (i = 0U; i < handle->config.digits; i++) {
        handle->config.gram[i] = 0x00U;
    }
    return tm1637_show(handle);
}

/* 将显存按自动地址递增方式写入所有位（从地址 0 开始），完成后打开显示。 */
int tm1637_show(tm1637_handle_t *handle)
{
    uint8_t i;
    uint8_t digits;

    if (handle == NULL || handle->config.gram == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    digits = handle->config.digits;

    if (tm1637_start(handle) != HAL_OK ||
        tm1637_write_byte(handle, TM1637_CMD_DATA_AUTO) != HAL_OK ||
        tm1637_stop(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (tm1637_start(handle) != HAL_OK ||
        tm1637_write_byte(handle, TM1637_CMD_ADDR_BASE) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    for (i = 0U; i < digits; i++) {
        if (tm1637_write_byte(handle, handle->config.gram[i]) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }
    if (tm1637_stop(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return tm1637_update_display(handle, true);
}

/* 修改显存中的单个段：x 为位索引（0..digits-1），y 为段索引 0..7，
 * 掩码 = 1<<y。仅改显存，需调用 show 才刷新。越界返回 HAL_INVALID_PARAM。
 */
int tm1637_draw_pixel(tm1637_handle_t *handle, uint8_t x, uint8_t y, bool on)
{
    uint8_t mask;

    if (handle == NULL || handle->config.gram == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (x >= handle->config.digits || y > 7U) {
        return (int)HAL_INVALID_PARAM;
    }

    mask = (uint8_t)(1UL << (y));
    if (on) {
        handle->config.gram[x] |= mask;
    } else {
        handle->config.gram[x] &= (uint8_t)~mask;
    }
    return HAL_OK;
}

/* 设置亮度档位 0..7 并立即生效；越界返回 HAL_INVALID_PARAM。 */
int tm1637_set_brightness(tm1637_handle_t *handle, uint8_t brightness)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (brightness > TM1637_BRIGHTNESS_MAX) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->config.brightness = brightness;
    return tm1637_update_display(handle, true);
}

/* 打开/关闭数码管显示（关闭时显存内容保留）。 */
int tm1637_set_display(tm1637_handle_t *handle, bool on)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return tm1637_update_display(handle, on);
}
