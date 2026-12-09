#include "ws2812b.h"
#include "ros.h"
#include "common.h"

#define WS2812B_BYTES_PER_LED       3U
#define WS2812B_SPI_BYTES_PER_LED   9U
#define WS2812B_RESET_DELAY_US      60U

/* 返回像素缓冲所需字节数（每灯 3 字节 GRB）。 */
uint32_t ws2812b_pixel_buffer_size(uint16_t led_count)
{
    return (uint32_t)led_count * WS2812B_BYTES_PER_LED;
}

/* 返回 SPI 编码缓冲所需字节数（每个数据字节展开为 3 字节码流）。 */
uint32_t ws2812b_encoded_buffer_size(uint16_t led_count)
{
    return (uint32_t)led_count * WS2812B_SPI_BYTES_PER_LED;
}

/* 将一个字节展开为 3 字节 SPI 码流 */
static void ws2812b_encode_byte(uint8_t value, uint8_t *out)
{
    uint32_t bits = 0U;
    uint8_t i;

    for (i = 0U; i < 8U; i++) {
        bits <<= 3;
        if ((value & 0x80U) != 0U) {
            bits |= 0x6U;   /* 110 */
        } else {
            bits |= 0x4U;   /* 100 */
        }
        value = (uint8_t)(value << 1);
    }

    out[0] = (uint8_t)((bits >> 16) & 0xFFU);
    out[1] = (uint8_t)((bits >> 8) & 0xFFU);
    out[2] = (uint8_t)(bits & 0xFFU);
}

/* 初始化 WS2812B 驱动（SPI 编码方式驱动）。
 * spi：SPI 设备；cs：片选（0 由 SPI 外设管理）；led_count：灯珠数；
 * pixels：像素缓冲（led_count*3 字节）；encoded：编码缓冲（led_count*9 字节）。
 * 建议 SPI 速率 2.4MHz（每位 LED 码占 3 个 SPI 位，约 1.25us）；初始化后清空像素。
 * 返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_OK。
 */
int ws2812b_init(ws2812b_handle_t *handle, hal_spi_t *spi, uint16_t cs,
                 uint16_t led_count, uint8_t *pixels, uint8_t *encoded)
{
    if (handle == NULL || spi == NULL || led_count == 0U ||
        pixels == NULL || encoded == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->spi.handle = spi;
    handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->led_count = led_count;
    handle->pixels = pixels;
    handle->encoded = encoded;
    handle->initialized = false;

    if (cs != 0U) {
        if (hal_gpio_config_output(cs, HAL_GPIO_HIGH) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }

    /* 建议 2.4MHz；平台不支持时保持原速率 */
    (void)hal_spi_set_speed(spi, 2400000U);

    (void)ws2812b_clear(handle);
    handle->initialized = true;
    LOG_INFO("ws2812b", "init ok, leds=%u", (unsigned)led_count);
    return HAL_OK;
}

/* 反初始化：清除初始化标志并解除缓冲指针。 */
int ws2812b_deinit(ws2812b_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->pixels = NULL;
    handle->encoded = NULL;
    return HAL_OK;
}

/* 设置单个灯珠颜色（写入像素缓冲，调用 show 后才输出）。
 * 缓冲内按 GRB 顺序存放；index 越界返回 HAL_INVALID_PARAM。
 */
int ws2812b_set_pixel(ws2812b_handle_t *handle, uint16_t index,
                      uint8_t red, uint8_t green, uint8_t blue)
{
    uint32_t offset;

    if (handle == NULL || index >= handle->led_count || handle->pixels == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    offset = (uint32_t)index * WS2812B_BYTES_PER_LED;
    handle->pixels[offset + 0U] = green;   /* WS2812B 数据顺序为 GRB */
    handle->pixels[offset + 1U] = red;
    handle->pixels[offset + 2U] = blue;
    return HAL_OK;
}

/* 将所有灯珠设为同一颜色（逐灯写入像素缓冲）。 */
int ws2812b_set_all(ws2812b_handle_t *handle, uint8_t red, uint8_t green, uint8_t blue)
{
    uint16_t i;
    int ret;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    for (i = 0U; i < handle->led_count; i++) {
        ret = ws2812b_set_pixel(handle, i, red, green, blue);
        if (ret != HAL_OK) {
            return ret;
        }
    }
    return HAL_OK;
}

/* 清空像素缓冲（全部置 0，即全灭），不会立即输出到灯带。 */
int ws2812b_clear(ws2812b_handle_t *handle)
{
    if (handle == NULL || handle->pixels == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    for (uint32_t i = 0U; i < ws2812b_pixel_buffer_size(handle->led_count); i++) {
        handle->pixels[i] = 0U;
    }
    return HAL_OK;
}

/* 将像素缓冲编码为 SPI 码流并整条发送。
 * 编码规则：1 位用 3 个 SPI 位表示（数据位 1 -> 110，0 -> 100），
 * 因此每字节展开为 3 字节；发送后拉低 >50us 作为锁存复位。
 * 返回 HAL_INVALID_PARAM 或 SPI 错误码。
 */
int ws2812b_show(ws2812b_handle_t *handle)
{
    uint16_t led;
    int ret;

    if (handle == NULL || !handle->initialized ||
        handle->pixels == NULL || handle->encoded == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    for (led = 0U; led < handle->led_count; led++) {
        uint32_t src = (uint32_t)led * WS2812B_BYTES_PER_LED;
        uint32_t dst = (uint32_t)led * WS2812B_SPI_BYTES_PER_LED;

        ws2812b_encode_byte(handle->pixels[src + 0U], &handle->encoded[dst + 0U]);
        ws2812b_encode_byte(handle->pixels[src + 1U], &handle->encoded[dst + 3U]);
        ws2812b_encode_byte(handle->pixels[src + 2U], &handle->encoded[dst + 6U]);
    }

    ret = hal_spi_dev_write_cs(&handle->spi, handle->encoded,
                              ws2812b_encoded_buffer_size(handle->led_count));
    if (ret != HAL_OK) {
        return ret;
    }

    /* 锁存复位：拉低 >50us（用宏定义的微秒值，避免 1ms 的过度等待） */
    hal_delay_us(WS2812B_RESET_DELAY_US);
    return HAL_OK;
}
