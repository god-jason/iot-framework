#include "ssd1306.h"
#include "ssd1306_register.h"
#include "ros.h"
#include "common.h"

/* 发送命令字节：I2C 模式按 16 字节分块（首字节 0x00 控制字），
 * SPI 模式拉低 DC 表示命令、片选内一次性发送。
 * 返回 HAL 层错误码。
 */
static int ssd1306_send_cmd(ssd1306_handle_t *handle, const uint8_t *cmd, size_t len)
{
    if (handle->config.bus_type == SSD1306_BUS_I2C) {
        uint8_t buf[17];
        size_t offset = 0U;

        while (offset < len) {
            size_t chunk = len - offset;
            int ret;

            if (chunk > sizeof(buf) - 1U) {
                chunk = sizeof(buf) - 1U;
            }
            buf[0] = SSD1306_CTRL_CMD;
            for (size_t i = 0U; i < chunk; i++) {
                buf[1 + i] = cmd[offset + i];
            }
            ret = hal_i2c_dev_write(&handle->config.i2c, buf, chunk + 1U);
            if (ret != HAL_OK) {
                return ret;
            }
            offset += chunk;
        }
        return HAL_OK;
    }

    hal_spi_dev_select(&handle->config.spi);
    (void)hal_gpio_write(handle->config.dc, HAL_GPIO_LOW);
    {
        int ret = hal_spi_dev_write(&handle->config.spi, cmd, len);
        hal_spi_dev_deselect(&handle->config.spi);
        return ret;
    }
}

/* 发送显示数据：I2C 模式首字节控制字为 0x40（数据流），
 * SPI 模式拉高 DC 表示数据。返回 HAL 层错误码。
 */
static int ssd1306_send_data(ssd1306_handle_t *handle, const uint8_t *data, size_t len)
{
    if (handle->config.bus_type == SSD1306_BUS_I2C) {
        uint8_t buf[17];
        size_t offset = 0U;

        while (offset < len) {
            size_t chunk = len - offset;
            int ret;

            if (chunk > sizeof(buf) - 1U) {
                chunk = sizeof(buf) - 1U;
            }
            buf[0] = SSD1306_CTRL_DATA;
            for (size_t i = 0U; i < chunk; i++) {
                buf[1 + i] = data[offset + i];
            }
            ret = hal_i2c_dev_write(&handle->config.i2c, buf, chunk + 1U);
            if (ret != HAL_OK) {
                return ret;
            }
            offset += chunk;
        }
        return HAL_OK;
    }

    hal_spi_dev_select(&handle->config.spi);
    (void)hal_gpio_write(handle->config.dc, HAL_GPIO_HIGH);
    {
        int ret = hal_spi_dev_write(&handle->config.spi, data, len);
        hal_spi_dev_deselect(&handle->config.spi);
        return ret;
    }
}

/* 设置写入窗口为指定页（page 0..7），列地址归零。
 * 页寻址模式下 GRAM 每页 8 行、每列 1 字节。
 */
static int ssd1306_set_window(ssd1306_handle_t *handle, uint8_t page)
{
    uint8_t cmd[3];

    cmd[0] = (uint8_t)(SSD1306_CMD_PAGE_START | (page & 0x07U));
    cmd[1] = SSD1306_CMD_COL_LOW;
    cmd[2] = SSD1306_CMD_COL_HIGH;
    return ssd1306_send_cmd(handle, cmd, sizeof(cmd));
}

/* 初始化 SSD1306（I2C 默认地址 0x3C，SPI 需提供 dc/res 等引脚）。
 * 流程：参数与总线校验 -> SPI 模式配置 DC 并做硬复位（10ms 低/10ms 高）
 * -> 下发固定初始化序列（时钟、复用率、电荷泵、水平寻址、对比度等）
 * -> 清屏。gram 必须是 width*height/8 字节的显存缓冲。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int ssd1306_init(ssd1306_handle_t *handle, const ssd1306_config_t *config)
{
    static const uint8_t init_cmds[] = {
        SSD1306_CMD_DISPLAY_OFF,
        SSD1306_CMD_SET_CLOCK, SSD1306_CLOCK_DIV,
        SSD1306_CMD_SET_MUX, SSD1306_MUX_RATIO_64,
        SSD1306_CMD_SET_OFFSET, 0x00U,
        SSD1306_CMD_SET_START_LINE,
        SSD1306_CMD_CHARGE_PUMP, SSD1306_CHARGE_PUMP_ON,
        SSD1306_CMD_ADDR_MODE, 0x02U,
        SSD1306_CMD_SEG_REMAP,
        SSD1306_CMD_COM_SCAN_DEC,
        SSD1306_CMD_COM_PINS, SSD1306_COM_PINS_64,
        SSD1306_CMD_SET_CONTRAST, 0x7FU,
        SSD1306_CMD_SET_PRECHARGE, SSD1306_PRECHARGE,
        SSD1306_CMD_SET_VCOM, SSD1306_VCOM_DESELECT,
        SSD1306_CMD_ENTIRE_ON,
        SSD1306_CMD_NORMAL_DISPLAY,
        SSD1306_CMD_DISPLAY_ON
    };

    if (handle == NULL || config == NULL || config->gram == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (config->bus_type == SSD1306_BUS_I2C) {
        if (config->i2c.handle == NULL) {
            return (int)HAL_INVALID_PARAM;
        }
    } else {
        if (config->spi.handle == NULL) {
            return (int)HAL_INVALID_PARAM;
        }
        if (hal_gpio_config_output(config->dc, HAL_GPIO_LOW) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        if (config->res != 0U) {
            (void)hal_gpio_config_output(config->res, HAL_GPIO_LOW);
            ros_sleep_ms(10U);
            (void)hal_gpio_write(config->res, HAL_GPIO_HIGH);
            ros_sleep_ms(10U);
        }
    }

    handle->config = *config;
    handle->width = SSD1306_WIDTH;
    handle->height = SSD1306_HEIGHT;
    handle->initialized = false;

    if (ssd1306_send_cmd(handle, init_cmds, sizeof(init_cmds)) != HAL_OK) {
        LOG_ERROR("ssd1306", "init sequence failed");
        return (int)HAL_IO_ERROR;
    }

    if (ssd1306_clear(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    LOG_INFO("ssd1306", "init ok (%s)", (config->bus_type == SSD1306_BUS_I2C) ? "I2C" : "SPI");
    return HAL_OK;
}

/* 反初始化：关闭显示并清除初始化标志（不清显存）。 */
int ssd1306_deinit(ssd1306_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        (void)ssd1306_set_display(handle, false);
    }
    handle->initialized = false;
    return HAL_OK;
}

/* 向屏发送原始命令（透传），返回 HAL 层错误码。 */
int ssd1306_write_cmd(ssd1306_handle_t *handle, const uint8_t *cmd, size_t len)
{
    if (handle == NULL || cmd == NULL || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return ssd1306_send_cmd(handle, cmd, len);
}

/* 向屏发送原始显示数据（透传），返回 HAL 层错误码。 */
int ssd1306_write_data(ssd1306_handle_t *handle, const uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    return ssd1306_send_data(handle, data, len);
}

/* 清屏：以 0x00 填充全部页并同步到屏。 */
int ssd1306_clear(ssd1306_handle_t *handle)
{
    return ssd1306_fill(handle, 0x00U);
}

/* 以指定字节图案填充显存并逐页写入屏。 */
int ssd1306_fill(ssd1306_handle_t *handle, uint8_t pattern)
{
    uint8_t page;
    uint8_t line[SSD1306_WIDTH];

    if (handle == NULL || handle->config.gram == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    for (size_t i = 0U; i < sizeof(line); i++) {
        line[i] = pattern;
    }

    for (page = 0U; page < SSD1306_PAGES; page++) {
        size_t offset = (size_t)page * SSD1306_WIDTH;

        for (size_t i = 0U; i < SSD1306_WIDTH; i++) {
            handle->config.gram[offset + i] = pattern;
        }
        if (ssd1306_set_window(handle, page) != HAL_OK ||
            ssd1306_send_data(handle, line, sizeof(line)) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }
    return HAL_OK;
}

/* 在显存中画点：按页寻址计算 index = (y/8)*width + x、掩码 = 1<<(y%8)。
 * on=true 置位，false 清位；坐标越界返回 HAL_INVALID_PARAM。
 * 仅改显存，需调用 show 才会刷新到屏。
 */
int ssd1306_draw_pixel(ssd1306_handle_t *handle, uint8_t x, uint8_t y, bool on)
{
    uint16_t index;
    uint8_t mask;

    if (handle == NULL || handle->config.gram == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (x >= handle->width || y >= handle->height) {
        return (int)HAL_INVALID_PARAM;
    }

    if (handle->config.mirror_x) {
        x = (uint8_t)(handle->width - 1U - x);
    }
    if (handle->config.mirror_y) {
        y = (uint8_t)(handle->height - 1U - y);
    }

    index = (uint16_t)((y / 8U) * handle->width + x);
    mask = (uint8_t)(1UL << (y % 8U));

    if (on) {
        handle->config.gram[index] |= mask;
    } else {
        handle->config.gram[index] &= (uint8_t)~mask;
    }
    return HAL_OK;
}

/* 将整屏显存同步到 OLED（逐页设置窗口并发送 128 字节）。 */
int ssd1306_show(ssd1306_handle_t *handle)
{
    uint8_t page;

    if (handle == NULL || handle->config.gram == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    for (page = 0U; page < SSD1306_PAGES; page++) {
        size_t offset = (size_t)page * SSD1306_WIDTH;

        if (ssd1306_set_window(handle, page) != HAL_OK ||
            ssd1306_send_data(handle, &handle->config.gram[offset], SSD1306_WIDTH) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }
    return HAL_OK;
}

/* 设置对比度（0..255，命令 0x81 后跟参数）。 */
int ssd1306_set_contrast(ssd1306_handle_t *handle, uint8_t contrast)
{
    uint8_t cmd[2] = { SSD1306_CMD_SET_CONTRAST, contrast };

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return ssd1306_send_cmd(handle, cmd, sizeof(cmd));
}

/* 打开/关闭显示（0xAF/0xAE），关闭时显存内容保留。 */
int ssd1306_set_display(ssd1306_handle_t *handle, bool on)
{
    uint8_t cmd = on ? SSD1306_CMD_DISPLAY_ON : SSD1306_CMD_DISPLAY_OFF;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return ssd1306_send_cmd(handle, &cmd, 1U);
}

/* 反色显示开关（0xA7 反色 / 0xA6 正常）。 */
int ssd1306_set_invert(ssd1306_handle_t *handle, bool invert)
{
    uint8_t cmd = invert ? SSD1306_CMD_INVERT_DISPLAY : SSD1306_CMD_NORMAL_DISPLAY;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return ssd1306_send_cmd(handle, &cmd, 1U);
}
