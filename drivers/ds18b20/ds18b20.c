#include "ds18b20.h"
#include "ds18b20_register.h"
#include "ros.h"
#include "common.h"

static void ds18b20_low(ds18b20_handle_t *handle)
{
    (void)hal_gpio_write(handle->pin, HAL_GPIO_LOW);
}

static void ds18b20_release(ds18b20_handle_t *handle)
{
    (void)hal_gpio_write(handle->pin, HAL_GPIO_HIGH);
}

static int ds18b20_sample(ds18b20_handle_t *handle)
{
    hal_gpio_level_e level = HAL_GPIO_LOW;

    if (hal_gpio_read(handle->pin, &level) != HAL_OK) {
        return 0;
    }
    return (level == HAL_GPIO_HIGH) ? 1 : 0;
}

/*
 * 写位时序：拉低 2us → 写 1 时释放（整位 60us），写 0 时保持低 60us。
 * 临界区从 3ms 降到约 62us，不再阻塞 tick。
 */
static void ds18b20_write_bit(ds18b20_handle_t *handle, uint8_t bit)
{
    uint32_t state = hal_irq_save();

    ds18b20_low(handle);
    hal_delay_us(2);
    if (bit != 0U) {
        ds18b20_release(handle);
    }
    hal_delay_us(60);
    ds18b20_release(handle);
    hal_irq_restore(state);
}

/* 读位时序：拉低 2us → 释放 → 10us 内采样（总线保持高电平 = 1） */
static uint8_t ds18b20_read_bit(ds18b20_handle_t *handle)
{
    uint8_t bit;
    uint32_t state = hal_irq_save();

    ds18b20_low(handle);
    hal_delay_us(2);
    ds18b20_release(handle);
    hal_delay_us(10);
    bit = (uint8_t)ds18b20_sample(handle);
    hal_delay_us(50);           /* 补足 60us 位时隙 */
    hal_irq_restore(state);
    return bit;
}

static void ds18b20_write_byte(ds18b20_handle_t *handle, uint8_t value)
{
    uint8_t i;

    for (i = 0U; i < 8U; i++) {
        ds18b20_write_bit(handle, (uint8_t)((value >> i) & 0x01U));
    }
}

static uint8_t ds18b20_read_byte(ds18b20_handle_t *handle)
{
    uint8_t i;
    uint8_t value = 0U;

    for (i = 0U; i < 8U; i++) {
        if (ds18b20_read_bit(handle) != 0U) {
            value = (uint8_t)(value | (1UL << (i)));
        }
    }
    return value;
}

int ds18b20_init(ds18b20_handle_t *handle, uint16_t pin)
{
    hal_gpio_config_t cfg;

    if (handle == NULL || pin == 0U) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->pin = pin;
    handle->initialized = false;

    /* 开漏输出 + 上拉：写 1 释放总线，同时可直接读取引脚电平 */
    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_OD;
    cfg.pull = HAL_GPIO_PULLUP;
    cfg.speed = HAL_GPIO_SPEED_HIGH;
    cfg.alternate = 0U;
    cfg.initial_level = HAL_GPIO_HIGH;

    if (hal_gpio_init(pin, &cfg) != HAL_OK) {
        LOG_ERROR("ds18b20", "gpio init failed");
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    if (ds18b20_reset(handle) != 1) {
        LOG_WARN("ds18b20", "no device on bus");
    }
    return HAL_OK;
}

int ds18b20_deinit(ds18b20_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->pin != 0U) {
        (void)hal_gpio_deinit(handle->pin);
    }
    handle->initialized = false;
    return HAL_OK;
}

int ds18b20_reset(ds18b20_handle_t *handle)
{
    int presence;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    hal_irq_disable();
    ds18b20_low(handle);
    ros_sleep_ms(1);
    ds18b20_release(handle);
    ros_sleep_ms(1);
    presence = ds18b20_sample(handle);
    ros_sleep_ms(1);
    hal_irq_enable();

    return (presence == 0) ? 1 : 0;
}

int ds18b20_start(ds18b20_handle_t *handle)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (ds18b20_reset(handle) != 1) {
        return (int)HAL_NOT_FOUND;
    }
    ds18b20_write_byte(handle, DS18B20_CMD_SKIP_ROM);
    ds18b20_write_byte(handle, DS18B20_CMD_CONVERT_T);
    return HAL_OK;
}

int ds18b20_read_scratchpad(ds18b20_handle_t *handle, uint8_t scratchpad[9])
{
    uint8_t i;

    if (handle == NULL || scratchpad == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (ds18b20_reset(handle) != 1) {
        return (int)HAL_NOT_FOUND;
    }
    ds18b20_write_byte(handle, DS18B20_CMD_SKIP_ROM);
    ds18b20_write_byte(handle, DS18B20_CMD_READ_SCRATCH);
    for (i = 0U; i < DS18B20_SCRATCHPAD_SIZE; i++) {
        scratchpad[i] = ds18b20_read_byte(handle);
    }

    if (hal_crc8_maxim(scratchpad, DS18B20_SCRATCHPAD_SIZE - 1U) != scratchpad[8]) {
        LOG_ERROR("ds18b20", "crc error");
        return (int)HAL_CRC_ERROR;
    }
    return HAL_OK;
}

int ds18b20_read(ds18b20_handle_t *handle, float *celsius)
{
    uint8_t scratchpad[DS18B20_SCRATCHPAD_SIZE];
    int16_t raw;
    int ret;

    if (celsius == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = ds18b20_start(handle);
    if (ret != HAL_OK) {
        return ret;
    }
    ros_sleep_ms(DS18B20_CONVERT_DELAY_MS);

    ret = ds18b20_read_scratchpad(handle, scratchpad);
    if (ret != HAL_OK) {
        return ret;
    }

    raw = (int16_t)((uint16_t)scratchpad[0] | ((uint16_t)scratchpad[1] << 8));
    *celsius = (float)raw * DS18B20_RESOLUTION_LSB;
    return HAL_OK;
}
