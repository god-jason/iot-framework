#include "ds18b20.h"
#include "ds18b20_register.h"
#include "ros.h"
#include "common.h"

/*
 * 驱动 1-Wire 总线为低电平。
 * handle：驱动句柄。
 */
static void ds18b20_low(ds18b20_handle_t *handle)
{
    (void)hal_gpio_write(handle->pin, HAL_GPIO_LOW);
}

/*
 * 释放 1-Wire 总线（开漏输出写高，由上拉电阻拉高）。
 * handle：驱动句柄。
 */
static void ds18b20_release(ds18b20_handle_t *handle)
{
    (void)hal_gpio_write(handle->pin, HAL_GPIO_HIGH);
}

/*
 * 采样总线电平。
 * handle：驱动句柄。返回 1 表示高电平、0 表示低电平或读取失败。
 */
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

/*
 * 按 1-Wire 时序写 1 字节（LSB 先），逐位调用 ds18b20_write_bit()。
 * handle：驱动句柄；value：待写字节。
 */
static void ds18b20_write_byte(ds18b20_handle_t *handle, uint8_t value)
{
    uint8_t i;

    for (i = 0U; i < 8U; i++) {
        ds18b20_write_bit(handle, (uint8_t)((value >> i) & 0x01U));
    }
}

/*
 * 按 1-Wire 时序读 1 字节（LSB 先），逐位调用 ds18b20_read_bit()。
 * handle：驱动句柄。返回读到的字节。
 */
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

/*
 * 初始化 DS18B20：把引脚配置为开漏输出并开启上拉，写 1 即释放总线，
 * 同时可直接读取引脚电平；初始化后发送复位脉冲探测器件（无器件仅告警）。
 * handle：驱动句柄；pin：1-Wire 数据引脚。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；GPIO 初始化失败 HAL_IO_ERROR。
 */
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

/*
 * 反初始化 DS18B20：释放 GPIO 并清除初始化标志。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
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

/*
 * 发送 1-Wire 复位脉冲并检测存在脉冲。
 * 拉低 1ms → 释放 → 等 1ms 后采样；存在脉冲为低电平说明总线上有器件。
 * 临界区内采用毫秒级等待，期间会阻塞调度。
 * handle：驱动句柄。返回 1 表示检测到器件，0 表示无器件；参数非法返回 HAL_INVALID_PARAM。
 */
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

/*
 * 启动一次温度转换：复位 → 跳过 ROM（单器件）→ 发送 Convert T 命令 0x44。
 * 转换耗时最长 750ms，调用方需等待后再读暂存器。
 * handle：驱动句柄。返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无器件 HAL_NOT_FOUND。
 */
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

/*
 * 读取 9 字节暂存器：复位 → 跳过 ROM → Read Scratchpad(0xBE) → 连续读 9 字节，
 * 并用 CRC8/Maxim 校验前 8 字节与第 9 字节 CRC 是否一致。
 * handle：驱动句柄；scratchpad：输出 9 字节暂存器。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；无器件 HAL_NOT_FOUND；CRC 错误 HAL_CRC_ERROR。
 */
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

/*
 * 读取温度（摄氏度）：启动转换 → 等待 750ms → 读暂存器 → 温度 = raw * 0.0625。
 * 暂存器第 0/1 字节为小端有符号温度值，12 位分辨率对应 1/16℃。
 * handle：驱动句柄；celsius：输出温度（℃）。
 * 返回 HAL_OK；celsius 为空 HAL_INVALID_PARAM；其它错误透传。
 */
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
