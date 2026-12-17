/*
 * tm1668.c - TM1668 数码管 + 按键扫描驱动（软件 3 线时序）
 *
 * 写时序（低位在前）：
 *   CS 拉低 → 每个 bit：CLK 低时置 DAT，CLK 拉高（>4us）锁存 → CS 拉高锁存命令；
 * 读时序：
 *   CS 拉低 → 发 0x42 → DAT 切上拉输入 → 连续读 count 字节（CLK 低电平期间采样）
 *   → CS 拉高 → DAT 切回输出。
 *
 * 命令：0x40 自增地址写显存；0xC0 起始地址；0x80|脉宽 显示开关；
 *       0x42 读按键。时序参数按芯片手册留足余量（时钟周期 >4us）。
 */

#include "tm1668.h"

#include "ros.h"
#include "common.h"

/*****************************************************************************
 * 内部常量
 *****************************************************************************/

/* 命令字 */
#define TM1668_CMD_WRITE_AUTO   0x40U   /* 自增地址写显存 */
#define TM1668_CMD_READ_KEY     0x42U   /* 读按键 */
#define TM1668_CMD_ADDR_BASE    0xC0U   /* 显存起始地址 */
#define TM1668_CMD_DISPLAY_OFF  0x80U   /* 关闭显示 */
#define TM1668_CMD_DISPLAY_ON   0x88U   /* 打开显示，或上脉宽位 */

#define TM1668_PULSE_MAX        7U      /* 脉宽 0..7 */

/*****************************************************************************
 * 位操作
 *****************************************************************************/

/* 写一个引脚电平。 */
static void tm1668_pin(uint16_t pin, hal_gpio_level_e level)
{
    (void)hal_gpio_write(pin, level);
}

/* 总线最短延时：芯片要求 CLK 高电平 >4us，这里按需留余量。 */
static void tm1668_wait(uint32_t us)
{
    hal_delay_us(us);
}

/* DAT 切为上拉输入（读按键期间由芯片驱动）。 */
static void tm1668_dat_input(tm1668_handle_t *handle)
{
    hal_gpio_config_t cfg;

    cfg.mode = HAL_GPIO_MODE_INPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_PULLUP;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0U;
    cfg.initial_level = HAL_GPIO_HIGH;
    (void)hal_gpio_init(handle->config.dat, &cfg);
}

/* DAT 切回推挽输出。 */
static void tm1668_dat_output(tm1668_handle_t *handle)
{
    (void)hal_gpio_config_output(handle->config.dat, HAL_GPIO_HIGH);
}

/* 送一个字节（低位在前），CS 保持低电平。 */
static void tm1668_write_byte(tm1668_handle_t *handle, uint8_t value)
{
    uint8_t i;

    tm1668_pin(handle->config.cs, HAL_GPIO_LOW);
    tm1668_wait(1U);
    for (i = 0U; i < 8U; i++) {
        tm1668_pin(handle->config.clk, HAL_GPIO_LOW);
        tm1668_wait(1U);
        tm1668_pin(handle->config.dat,
                   ((value & 0x01U) != 0U) ? HAL_GPIO_HIGH : HAL_GPIO_LOW);
        value >>= 1;
        tm1668_wait(2U);
        tm1668_pin(handle->config.clk, HAL_GPIO_HIGH);
        tm1668_wait(5U);        /* 时钟高电平需 >4us */
    }
}

/* 读一个字节（低位在前）：CLK 低电平期间采样 DAT。 */
static uint8_t tm1668_read_byte(tm1668_handle_t *handle)
{
    uint8_t i;
    uint8_t value = 0U;

    tm1668_pin(handle->config.cs, HAL_GPIO_LOW);
    tm1668_wait(1U);
    for (i = 0U; i < 8U; i++) {
        hal_gpio_level_e level = HAL_GPIO_LOW;

        tm1668_pin(handle->config.clk, HAL_GPIO_LOW);
        tm1668_wait(5U);
        (void)hal_gpio_read(handle->config.dat, &level);
        if (level == HAL_GPIO_HIGH) {
            value |= (uint8_t)(1U << i);
        }
        tm1668_pin(handle->config.clk, HAL_GPIO_HIGH);
        tm1668_wait(1U);
    }
    return value;
}

/* 下发一条 1 字节命令：CS 拉高锁存。 */
static void tm1668_command(tm1668_handle_t *handle, uint8_t cmd)
{
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(2U);
    tm1668_write_byte(handle, cmd);
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(4U);
}

/* 显示控制字节 = 0x88 | 脉宽。 */
static uint8_t tm1668_display_cmd(const tm1668_handle_t *handle)
{
    return (uint8_t)(TM1668_CMD_DISPLAY_ON |
                     (handle->config.pulse_width & TM1668_PULSE_MAX));
}

/*****************************************************************************
 * 对外接口
 *****************************************************************************/

/* 初始化：校验配置、把三根线配成推挽输出，并下发自增写模式与开显示命令。 */
int tm1668_init(tm1668_handle_t *handle, const tm1668_config_t *config)
{
    if ((handle == NULL) || (config == NULL) || (config->ram == NULL)) {
        return (int)HAL_INVALID_PARAM;
    }
    if ((config->cs == 0U) || (config->clk == 0U) || (config->dat == 0U)) {
        return (int)HAL_INVALID_PARAM;
    }
    if ((config->ram_len == 0U) || (config->ram_len > TM1668_RAM_SIZE)) {
        return (int)HAL_INVALID_PARAM;
    }
    if (config->pulse_width > TM1668_PULSE_MAX) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->config = *config;
    handle->initialized = false;

    if (hal_gpio_config_output(config->cs, HAL_GPIO_HIGH) != HAL_OK ||
        hal_gpio_config_output(config->clk, HAL_GPIO_HIGH) != HAL_OK ||
        hal_gpio_config_output(config->dat, HAL_GPIO_HIGH) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    memset(handle->config.ram, 0, handle->config.ram_len);

    /* 自增地址模式 + 开显示（清空状态） */
    tm1668_command(handle, TM1668_CMD_WRITE_AUTO);
    tm1668_write_byte(handle, TM1668_CMD_ADDR_BASE);
    {
        size_t i;

        for (i = 0U; i < handle->config.ram_len; i++) {
            tm1668_write_byte(handle, 0x00U);
        }
    }
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(4U);
    tm1668_command(handle, tm1668_display_cmd(handle));

    handle->initialized = true;
    LOG_INFO("tm1668", "init ok, ram=%u", (unsigned)config->ram_len);
    return (int)HAL_OK;
}

/* 反初始化：关闭显示并清除初始化标志。 */
int tm1668_deinit(tm1668_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        tm1668_command(handle, TM1668_CMD_DISPLAY_OFF);
    }
    handle->initialized = false;
    return (int)HAL_OK;
}

/* 清空显存并刷新到数码管。 */
int tm1668_clear(tm1668_handle_t *handle)
{
    if ((handle == NULL) || (handle->config.ram == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    memset(handle->config.ram, 0, handle->config.ram_len);
    return tm1668_show(handle);
}

/* 显存整块写入（0xC0 起自增）后打开显示。 */
int tm1668_show(tm1668_handle_t *handle)
{
    size_t i;

    if ((handle == NULL) || (handle->config.ram == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(2U);
    tm1668_write_byte(handle, TM1668_CMD_WRITE_AUTO);
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(4U);

    tm1668_write_byte(handle, TM1668_CMD_ADDR_BASE);
    for (i = 0U; i < handle->config.ram_len; i++) {
        tm1668_write_byte(handle, handle->config.ram[i]);
    }
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(4U);

    tm1668_command(handle, tm1668_display_cmd(handle));
    return (int)HAL_OK;
}

/* 修改显存中的一个段码字节，仅写内存，需 show 后生效。 */
int tm1668_draw_byte(tm1668_handle_t *handle, uint8_t pos, uint8_t segment)
{
    if ((handle == NULL) || (handle->config.ram == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (pos >= handle->config.ram_len) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->config.ram[pos] = segment;
    return (int)HAL_OK;
}

/* 读按键矩阵：一次 0x42 命令读 count 个字节，位为 1 表示按下。 */
int tm1668_read_keys(tm1668_handle_t *handle, uint8_t *keys, size_t count)
{
    size_t i;

    if ((handle == NULL) || (keys == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if ((count == 0U) || (count > TM1668_KEY_BYTES)) {
        return (int)HAL_INVALID_PARAM;
    }

    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(1U);
    tm1668_pin(handle->config.clk, HAL_GPIO_HIGH);
    tm1668_pin(handle->config.dat, HAL_GPIO_HIGH);
    tm1668_wait(2U);

    tm1668_write_byte(handle, TM1668_CMD_READ_KEY);
    tm1668_wait(2U);

    tm1668_dat_input(handle);
    for (i = 0U; i < count; i++) {
        keys[i] = tm1668_read_byte(handle);
    }
    tm1668_pin(handle->config.cs, HAL_GPIO_HIGH);
    tm1668_wait(1U);
    tm1668_dat_output(handle);
    return (int)HAL_OK;
}

/* 打开/关闭显示，显存内容保留。 */
int tm1668_set_display(tm1668_handle_t *handle, bool on)
{
    if ((handle == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    tm1668_command(handle, on ? tm1668_display_cmd(handle)
                              : (uint8_t)TM1668_CMD_DISPLAY_OFF);
    return (int)HAL_OK;
}

/* 设置显示脉宽 0..7（对应 1/16 ~ 14/16）并立即生效。 */
int tm1668_set_pulse_width(tm1668_handle_t *handle, uint8_t pulse_width)
{
    if ((handle == NULL) || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (pulse_width > TM1668_PULSE_MAX) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->config.pulse_width = pulse_width;
    tm1668_command(handle, tm1668_display_cmd(handle));
    return (int)HAL_OK;
}
