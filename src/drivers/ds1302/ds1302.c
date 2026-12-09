#include "ds1302.h"
#include "ds1302_register.h"
#include "ros.h"
#include "common.h"

/* ---------------- BCD 辅助 ---------------- */

/*
 * 二进制转 BCD：高半字节十位、低半字节个位。
 * value：0~99 的二进制值。返回 BCD 编码。
 */
static uint8_t ds1302_bin_to_bcd(uint8_t value)
{
    return (uint8_t)(((value / 10U) << 4) | (value % 10U));
}

/*
 * BCD 转二进制：高半字节乘 10 加低半字节。
 * value：BCD 编码。返回二进制值。
 */
static uint8_t ds1302_bcd_to_bin(uint8_t value)
{
    return (uint8_t)(((value >> 4) & 0x0FU) * 10U + (value & 0x0FU));
}

/* ---------------- 三线时序 ---------------- */

/*
 * 设置片选 CE 电平；整体器件事务必须在 CE 高电平期间完成。
 * handle：驱动句柄；level：目标电平。
 */
static void ds1302_ce(ds1302_handle_t *handle, hal_gpio_level_e level)
{
    (void)hal_gpio_write(handle->ce, level);
}

/*
 * 三线总线写 1 字节（LSB 先）：SCLK 低时更新数据，SCLK 上升沿由 DS1302 采样。
 * 每位在 SCLK 低/高各保持 1us，满足器件的时序要求。
 * handle：驱动句柄；value：待写字节。
 */
static void ds1302_write_byte(ds1302_handle_t *handle, uint8_t value)
{
    uint8_t i;

    (void)hal_gpio_config_output(handle->io, HAL_GPIO_HIGH);
    for (i = 0U; i < 8U; i++) {
        (void)hal_gpio_write(handle->sclk, HAL_GPIO_LOW);
        (void)hal_gpio_write(handle->io,
                                ((value & (uint8_t)(1UL << (i))) != 0U) ? HAL_GPIO_HIGH
                                                                       : HAL_GPIO_LOW);
        hal_delay_us(1);
        /* DS1302 在 SCLK 上升沿采样 */
        (void)hal_gpio_write(handle->sclk, HAL_GPIO_HIGH);
        hal_delay_us(1);
    }
    (void)hal_gpio_write(handle->sclk, HAL_GPIO_LOW);
}

/*
 * 三线总线读 1 字节（LSB 先）：DS1302 在 SCLK 下降沿输出，主机随后拉高采样。
 * 读取期间 IO 切换为上拉输入，结束后恢复推挽输出高电平。
 * handle：驱动句柄。返回读到的字节。
 */
static uint8_t ds1302_read_byte(ds1302_handle_t *handle)
{
    uint8_t i;
    uint8_t value = 0U;

    (void)hal_gpio_config_input(handle->io, HAL_GPIO_PULLUP);
    for (i = 0U; i < 8U; i++) {
        (void)hal_gpio_write(handle->sclk, HAL_GPIO_LOW);
        hal_delay_us(1);
        /* DS1302 在 SCLK 下降沿输出，此处采样 */
        (void)hal_gpio_write(handle->sclk, HAL_GPIO_HIGH);
        if (hal_gpio_read_level(handle->io) > 0) {
            value = (uint8_t)(value | (uint8_t)(1UL << (i)));
        }
        hal_delay_us(1);
    }
    (void)hal_gpio_write(handle->sclk, HAL_GPIO_LOW);
    (void)hal_gpio_config_output(handle->io, HAL_GPIO_HIGH);
    return value;
}

/*
 * 连续写寄存器：拉高 CE → 写命令 → 依次写 len 字节 → 拉低 CE。
 * 整个事务在关中断临界区内完成，避免任务切换导致位流错位。
 * handle：驱动句柄；cmd：寄存器命令字节；data：数据；len：长度。
 * 返回 HAL_OK（GPIO 写失败不单独上报）。
 */
static int ds1302_write_regs(ds1302_handle_t *handle, uint8_t cmd,
                             const uint8_t *data, size_t len)
{
    size_t i;
    uint32_t state;

    /* 整个事务（CE 有效期间）必须原子：中途被任务切换会让位流错位 */
    state = hal_irq_save();
    ds1302_ce(handle, HAL_GPIO_HIGH);
    hal_delay_us(1);
    ds1302_write_byte(handle, cmd);
    for (i = 0U; i < len; i++) {
        ds1302_write_byte(handle, data[i]);
    }
    ds1302_ce(handle, HAL_GPIO_LOW);
    hal_irq_restore(state);
    return HAL_OK;
}

/*
 * 连续读寄存器：命令字节 = 写命令 | 0x01，其余事务与写相同，均在关中断临界区内。
 * handle：驱动句柄；cmd：写寄存器命令；data：输出缓冲；len：长度。
 * 返回 HAL_OK。
 */
static int ds1302_read_regs(ds1302_handle_t *handle, uint8_t cmd, uint8_t *data, size_t len)
{
    size_t i;
    uint32_t state;

    state = hal_irq_save();
    ds1302_ce(handle, HAL_GPIO_HIGH);
    hal_delay_us(1);
    /* 读命令 = 写命令 | 0x01 */
    ds1302_write_byte(handle, (uint8_t)(cmd | 0x01U));
    for (i = 0U; i < len; i++) {
        data[i] = ds1302_read_byte(handle);
    }
    ds1302_ce(handle, HAL_GPIO_LOW);
    hal_irq_restore(state);
    return HAL_OK;
}

/* ---------------- 公开 API ---------------- */

/*
 * 初始化 DS1302 实时时钟：配置 CE/SCLK 为低电平输出、IO 为高电平输出，
 * 并解除写保护以便后续设置时间。
 * handle：驱动句柄；ce/sclk/io：三线接口引脚（不能为 0）。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；GPIO 配置失败 HAL_IO_ERROR。
 */
int ds1302_init(ds1302_handle_t *handle, uint16_t ce, uint16_t sclk, uint16_t io)
{
    if (handle == NULL || ce == 0U || sclk == 0U || io == 0U) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->ce = ce;
    handle->sclk = sclk;
    handle->io = io;
    handle->initialized = false;

    if (hal_gpio_config_output(ce, HAL_GPIO_LOW) != HAL_OK ||
        hal_gpio_config_output(sclk, HAL_GPIO_LOW) != HAL_OK ||
        hal_gpio_config_output(io, HAL_GPIO_HIGH) != HAL_OK) {
        LOG_ERROR("ds1302", "gpio init failed");
        return (int)HAL_IO_ERROR;
    }

    handle->initialized = true;
    /* 解除写保护，便于后续设置时间 */
    (void)ds1302_set_write_protect(handle, false);
    LOG_INFO("ds1302", "init ok");
    return HAL_OK;
}

/*
 * 反初始化 DS1302：恢复写保护，CE 拉低，并把三根信号线切为无上下拉输入。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM；
 * 未初始化 HAL_NOT_READY。
 */
int ds1302_deinit(ds1302_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (!handle->initialized) {
        return (int)HAL_NOT_READY;
    }

    (void)ds1302_set_write_protect(handle, true);
    ds1302_ce(handle, HAL_GPIO_LOW);
    (void)hal_gpio_config_input(handle->ce, HAL_GPIO_NOPULL);
    (void)hal_gpio_config_input(handle->sclk, HAL_GPIO_NOPULL);
    (void)hal_gpio_config_input(handle->io, HAL_GPIO_NOPULL);
    handle->initialized = false;
    return HAL_OK;
}

/*
 * 设置/清除写保护位（WP 寄存器：bit7=1 保护，=0 允许写）。
 * handle：驱动句柄；enable：true 开启写保护。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int ds1302_set_write_protect(ds1302_handle_t *handle, bool enable)
{
    uint8_t value = enable ? DS1302_WP_ENABLE : DS1302_WP_DISABLE;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    return ds1302_write_regs(handle, DS1302_REG_WRITE_PROTECT, &value, 1U);
}

/*
 * 配置涓流充电寄存器：TCS 为 0b10xx 才允许写入充电参数，0x00 表示关闭。
 * 写该寄存器前必须先解除写保护。
 * handle：驱动句柄；config：充电配置字节。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；解除写保护失败 HAL_IO_ERROR。
 */
int ds1302_set_trickle_charger(ds1302_handle_t *handle, uint8_t config)
{
    uint8_t value = config;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    /* TCS 位为 0b10xx 才允许写入充电参数，否则保持关闭 */
    if (value != DS1302_TRICKLE_DISABLE && (value & 0xA0U) != 0xA0U) {
        return (int)HAL_INVALID_PARAM;
    }
    /* 涓流充电寄存器受写保护控制 */
    if (ds1302_set_write_protect(handle, false) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return ds1302_write_regs(handle, DS1302_REG_TRICKLE_CHARGE, &value, 1U);
}

/*
 * 设置时间：校验各字段范围后转为 BCD，从秒寄存器起连续写 7 字节
 * （秒/分/时/日/月/星期/年）。秒寄存器 bit7(CH)=0 用于启动振荡器；
 * 小时按 24 小时制写入（bit7=0）。年份仅支持 2000~2099。
 * handle：驱动句柄；time：待设置的时间。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；解除写保护失败 HAL_IO_ERROR。
 */
int ds1302_set_time(ds1302_handle_t *handle, const ds1302_time_t *time)
{
    uint8_t buf[7];

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (time->year < 2000U || time->year > 2099U ||
        time->month < 1U || time->month > 12U ||
        time->day < 1U || time->day > 31U ||
        time->hour > 23U || time->minute > 59U || time->second > 59U ||
        time->weekday < 1U || time->weekday > 7U) {
        return (int)HAL_INVALID_PARAM;
    }

    /* 秒寄存器 bit7 (CH) 写 0 表示启动振荡器 */
    buf[0] = ds1302_bin_to_bcd(time->second);
    buf[1] = ds1302_bin_to_bcd(time->minute);
    buf[2] = ds1302_bin_to_bcd(time->hour);       /* 24 小时制，bit7=0 */
    buf[3] = ds1302_bin_to_bcd(time->day);
    buf[4] = ds1302_bin_to_bcd(time->month);
    buf[5] = time->weekday;
    buf[6] = ds1302_bin_to_bcd((uint8_t)(time->year - 2000U));

    if (ds1302_set_write_protect(handle, false) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return ds1302_write_regs(handle, DS1302_REG_SECONDS, buf, sizeof(buf));
}

/*
 * 读取时间：从秒寄存器起连续读 7 字节，按 BCD 解码；兼容 12 小时制
 * （bit5=PM，12AM 记为 0 点）与 24 小时制，年份返回 2000+年值。
 * handle：驱动句柄；time：输出时间。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；读失败透传。
 */
int ds1302_get_time(ds1302_handle_t *handle, ds1302_time_t *time)
{
    uint8_t buf[7];
    uint8_t hour;
    uint8_t second;
    int ret;

    if (handle == NULL || time == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = ds1302_read_regs(handle, DS1302_REG_SECONDS, buf, sizeof(buf));
    if (ret != HAL_OK) {
        return ret;
    }

    second = ds1302_bcd_to_bin((uint8_t)(buf[0] & 0x7FU));
    hour = buf[2];
    if ((hour & DS1302_HOUR_12H_MODE) != 0U) {
        /* 12 小时制：bit5 = PM */
        uint8_t h12 = ds1302_bcd_to_bin((uint8_t)(hour & DS1302_HOUR_12H_MASK));
        uint8_t pm = ((hour & DS1302_HOUR_PM) != 0U) ? 1U : 0U;

        if (h12 == 12U) {
            h12 = 0U;
        }
        hour = (uint8_t)(h12 + pm * 12U);
    } else {
        hour = ds1302_bcd_to_bin((uint8_t)(hour & DS1302_HOUR_24H_MASK));
    }

    time->second = second;
    time->minute = ds1302_bcd_to_bin(buf[1]);
    time->hour = hour;
    time->day = ds1302_bcd_to_bin((uint8_t)(buf[3] & DS1302_DATE_MASK));
    time->month = ds1302_bcd_to_bin((uint8_t)(buf[4] & DS1302_MONTH_MASK));
    time->weekday = (uint8_t)(buf[5] & DS1302_WEEKDAY_MASK);
    time->year = (uint16_t)(2000U + ds1302_bcd_to_bin(buf[6]));
    return HAL_OK;
}

/*
 * 读取片内 RAM：共 DS1302_RAM_SIZE 字节，寄存器地址按 offset*2 计算
 * （RAM 寄存器位于偶地址），支持跨多个 RAM 寄存器连续读。
 * handle：驱动句柄；offset：RAM 偏移；data：输出缓冲；len：长度。
 * 返回 HAL_OK；参数非法/越界或未初始化 HAL_INVALID_PARAM；读失败透传。
 */
int ds1302_read_ram(ds1302_handle_t *handle, uint8_t offset, uint8_t *data, size_t len)
{
    uint8_t cmd;

    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    if (offset >= DS1302_RAM_SIZE || (size_t)offset + len > DS1302_RAM_SIZE) {
        return (int)HAL_INVALID_PARAM;
    }

    cmd = (uint8_t)(DS1302_RAM_BASE + (uint8_t)(offset * 2U));
    return ds1302_read_regs(handle, cmd, data, len);
}

/*
 * 写入片内 RAM：地址同样按 offset*2 计算；写前必须先解除写保护。
 * handle：驱动句柄；offset：RAM 偏移；data：待写数据；len：长度。
 * 返回 HAL_OK；参数非法/越界或未初始化 HAL_INVALID_PARAM；
 * 解除写保护失败 HAL_IO_ERROR；写失败透传。
 */
int ds1302_write_ram(ds1302_handle_t *handle, uint8_t offset, const uint8_t *data, size_t len)
{
    uint8_t cmd;

    if (handle == NULL || data == NULL || !handle->initialized || len == 0U) {
        return (int)HAL_INVALID_PARAM;
    }
    if (offset >= DS1302_RAM_SIZE || (size_t)offset + len > DS1302_RAM_SIZE) {
        return (int)HAL_INVALID_PARAM;
    }

    cmd = (uint8_t)(DS1302_RAM_BASE + (uint8_t)(offset * 2U));
    if (ds1302_set_write_protect(handle, false) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return ds1302_write_regs(handle, cmd, data, len);
}
