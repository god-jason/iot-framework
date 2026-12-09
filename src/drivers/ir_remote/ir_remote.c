#include <string.h>
#include "ir_remote.h"
#include "ir_remote_register.h"
#include "ros.h"
#include "common.h"

/*
 * 统一参数检查：句柄为空或未初始化时直接返回 HAL_INVALID_PARAM。
 * 仅用于返回 int 的函数；宏体用反斜杠续行，说明只能写在宏定义上方。
 */
#define IR_CHECK(h) \
    do { if ((h) == NULL || !(h)->initialized) { return (int)HAL_INVALID_PARAM; } } while (0)

/*
 * 载波调制：period 为载波周期（38kHz → 约 26us），
 * 高/低各半周期，用微秒忙等产生；整段关中断保证波形不被拉长。
 */
static void ir_mark(ir_remote_handle_t *h, uint32_t duration_us)
{
    uint32_t period = 1000000U / (uint32_t)h->carrier_khz;
    uint32_t half;
    uint32_t elapsed = 0U;
    uint32_t state;

    if (period < 2U) { period = 2U; }
    half = period / 2U;

    state = hal_irq_save();
    while (elapsed < duration_us) {
        (void)hal_gpio_write(h->tx_pin, HAL_GPIO_HIGH);
        hal_delay_us(half);
        (void)hal_gpio_write(h->tx_pin, HAL_GPIO_LOW);
        hal_delay_us(period - half);
        elapsed += period;
    }
    hal_irq_restore(state);
}

/* 空闲段：保持低电平 duration_us（不调制载波） */
static void ir_space(ir_remote_handle_t *h, uint32_t duration_us)
{
    (void)hal_gpio_write(h->tx_pin, HAL_GPIO_LOW);
    hal_delay_us(duration_us);
}

/*
 * 设置发射载波频率（典型 38kHz），仅影响 ir_mark() 的调制周期。
 * h：驱动句柄；carrier_khz：载波频率，仅接受 20~60kHz。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int ir_remote_set_carrier(ir_remote_handle_t *h, uint16_t carrier_khz)
{
    IR_CHECK(h);
    if (carrier_khz < 20U || carrier_khz > 60U) { return (int)HAL_INVALID_PARAM; }
    h->carrier_khz = carrier_khz;
    return HAL_OK;
}

/*
 * 发送一个 NEC 数据位：560us 载波 mark + 560us（0）或 1690us（1）空闲 space。
 * h：驱动句柄；bit：位值。
 */
static void ir_send_bit(ir_remote_handle_t *h, uint8_t bit)
{
    ir_mark(h, IR_NEC_BIT_MARK);
    ir_space(h, (bit != 0U) ? IR_NEC_ONE_SPACE : IR_NEC_ZERO_SPACE);
}

/*
 * 按 NEC 协议发送一帧：9ms 引导 mark + 4.5ms space，然后依次发送
 * 地址、地址反码、命令、命令反码共 4 字节（每字节 LSB 先），最后 560us 结束 mark。
 * h：驱动句柄（需已配置 tx_pin）；address：8 位地址；command：8 位命令。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；未配置发送引脚 HAL_NOT_SUPPORTED。
 * 该函数为忙等发射，整帧约 67.5ms，期间占用 CPU。
 */
int ir_remote_send_nec(ir_remote_handle_t *h, uint8_t address, uint8_t command)
{
    uint8_t bytes[4];
    size_t i;
    size_t bit;
    IR_CHECK(h);
    if (h->tx_pin == 0U) { return (int)HAL_NOT_SUPPORTED; }
    bytes[0] = address;
    bytes[1] = (uint8_t)~address;
    bytes[2] = command;
    bytes[3] = (uint8_t)~command;
    ir_mark(h, IR_NEC_LEADER_MARK);
    ir_space(h, IR_NEC_LEADER_SPACE);
    for (i = 0U; i < 4U; i++) {
        for (bit = 0U; bit < 8U; bit++) {
            ir_send_bit(h, (uint8_t)((bytes[i] >> bit) & 0x01U));
        }
    }
    ir_mark(h, IR_NEC_STOP_MARK);
    (void)hal_gpio_write(h->tx_pin, HAL_GPIO_LOW);
    return HAL_OK;
}

/*
 * 把 NEC 帧编码为电平持续时间数组（单位 us），供外部用定时器/PWM 回放。
 * 数组布局：引导 mark、引导 space、32 组（mark, space）、结束 mark。
 * frame：待编码帧；timings：输出数组；max_timings：数组容量；count：输出实际长度。
 * 返回 HAL_OK；参数为空或未初始化 HAL_INVALID_PARAM；容量不足 HAL_OVERFLOW。
 */
int ir_remote_encode_nec(const ir_remote_frame_t *frame, uint16_t *timings,
                         size_t max_timings, size_t *count)
{
    uint8_t bytes[4];
    size_t n = 0U;
    size_t i;
    size_t bit;
    if (frame == NULL || timings == NULL || count == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (max_timings < IR_NEC_TIMINGS_MIN + 1U) { return (int)HAL_OVERFLOW; }
    bytes[0] = frame->address;
    bytes[1] = (uint8_t)~frame->address;
    bytes[2] = frame->command;
    bytes[3] = (uint8_t)~frame->command;
    timings[n++] = IR_NEC_LEADER_MARK;
    timings[n++] = IR_NEC_LEADER_SPACE;
    for (i = 0U; i < 4U; i++) {
        for (bit = 0U; bit < 8U; bit++) {
            timings[n++] = IR_NEC_BIT_MARK;
            timings[n++] = ((bytes[i] >> bit) & 0x01U) != 0U ? IR_NEC_ONE_SPACE
                                                             : IR_NEC_ZERO_SPACE;
        }
    }
    timings[n++] = IR_NEC_STOP_MARK;
    *count = n;
    return HAL_OK;
}

/*
 * 解码 NEC 时序数组：校验引导 mark/space 与每位 mark/space 的容差范围，
 * 并按 LSB 先还原 4 字节；要求命令与其反码异或为 0xFF。
 * timings：时序数组；count：元素个数；frame：输出解码结果。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；时序/校验不符 HAL_CRC_ERROR。
 */
int ir_remote_decode_nec(const uint16_t *timings, size_t count, ir_remote_frame_t *frame)
{
    uint8_t bytes[4] = { 0U, 0U, 0U, 0U };
    size_t i;
    if (timings == NULL || frame == NULL) { return (int)HAL_INVALID_PARAM; }
    if (count < IR_NEC_TIMINGS_MIN) { return (int)HAL_INVALID_PARAM; }
    if (timings[0] < IR_NEC_LEADER_MARK_MIN || timings[0] > IR_NEC_LEADER_MARK_MAX ||
        timings[1] < IR_NEC_LEADER_SPACE_MIN || timings[1] > IR_NEC_LEADER_SPACE_MAX) {
        return (int)HAL_CRC_ERROR;
    }
    for (i = 0U; i < IR_NEC_BITS; i++) {
        uint16_t mark = timings[2U + i * 2U];
        uint16_t space = timings[3U + i * 2U];
        if (mark < IR_NEC_MARK_MIN || mark > IR_NEC_MARK_MAX) {
            return (int)HAL_CRC_ERROR;
        }
        if (space >= IR_NEC_SPACE_ONE_MIN && space <= IR_NEC_SPACE_ONE_MAX) {
            bytes[i / 8U] |= (uint8_t)(1U << (i % 8U));
        } else if (space < IR_NEC_SPACE_ZERO_MIN || space > IR_NEC_SPACE_ZERO_MAX) {
            return (int)HAL_CRC_ERROR;
        }
    }
    if ((bytes[2] ^ bytes[3]) != 0xFF) { return (int)HAL_CRC_ERROR; }
    frame->address = bytes[0];
    frame->command = bytes[2];
    frame->address_inverted = ((bytes[0] ^ bytes[1]) == 0xFF);
    return HAL_OK;
}

/*
 * 从接收头采样一帧时序：先等待引导 mark（接收头闲置为高，收到载波拉低），
 * 再以 IR_POLL_US 为步长逐段测量电平持续时间，遇到超过 IR_IDLE_US 的空闲或
 * 缓冲写满即结束。
 * h：驱动句柄（需已配置 rx_pin）；timings：输出时序数组；max_timings：容量；
 * count：输出实际段数；timeout_ms：等待引导 mark 的超时。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；未配置接收引脚 HAL_NOT_SUPPORTED；
 * 等待超时或有效段不足 HAL_TIMEOUT；GPIO 读失败 HAL_IO_ERROR。
 */
int ir_remote_recv(ir_remote_handle_t *h, uint16_t *timings, size_t max_timings,
                   size_t *count, uint32_t timeout_ms)
{
    size_t n = 0U;
    uint32_t start;
    int level;

    IR_CHECK(h);
    if (timings == NULL || max_timings == 0U) { return (int)HAL_INVALID_PARAM; }
    if (h->rx_pin == 0U) { return (int)HAL_NOT_SUPPORTED; }
    if (count != NULL) { *count = 0U; }

    level = hal_gpio_read_level(h->rx_pin);
    if (level < 0) { return (int)HAL_IO_ERROR; }
    start = hal_tick_get();
    /* 等待引导 mark（接收头闲置为高，收到载波拉低） */
    while (level != 0) {
        level = hal_gpio_read_level(h->rx_pin);
        if (level < 0) { return (int)HAL_IO_ERROR; }
        if ((uint32_t)(hal_tick_get() - start) > timeout_ms) {
            return (int)HAL_TIMEOUT;
        }
        hal_delay_us(IR_POLL_US);
    }
    /* 逐段测量电平持续时间，直到帧结束或缓冲满 */
    while (n < max_timings) {
        int current = level;
        uint32_t ticks = 0U;
        while (hal_gpio_read_level(h->rx_pin) == current) {
            hal_delay_us(IR_POLL_US);
            ticks++;
            if (ticks * IR_POLL_US > IR_MAX_SEGMENT_US) { break; }
        }
        timings[n++] = (uint16_t)(ticks * IR_POLL_US);
        level = hal_gpio_read_level(h->rx_pin);
        if (level < 0) { return (int)HAL_IO_ERROR; }
        if (timings[n - 1U] >= IR_IDLE_US && level != 0) { break; }
    }
    if (count != NULL) { *count = n; }
    return (n >= IR_NEC_TIMINGS_MIN) ? HAL_OK : (int)HAL_TIMEOUT;
}

/*
 * 初始化红外收发驱动：清零句柄，记录收发引脚，默认载波 38kHz、超时 100ms；
 * tx_pin 配置为低电平输出，rx_pin 配置为上拉输入。引脚为 0 表示该方向不使用。
 * handle：驱动句柄；tx_pin：发送引脚；rx_pin：接收引脚（两者不能同时为 0）。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；GPIO 配置失败 HAL_IO_ERROR。
 */
int ir_remote_init(ir_remote_handle_t *handle, uint16_t tx_pin, uint16_t rx_pin)
{
    if (handle == NULL || (tx_pin == 0U && rx_pin == 0U)) {
        return (int)HAL_INVALID_PARAM;
    }
    (void)memset(handle, 0, sizeof(*handle));
    handle->tx_pin = tx_pin;
    handle->rx_pin = rx_pin;
    handle->carrier_khz = IR_NEC_CARRIER_KHZ_DEFAULT;
    handle->timeout_ms = 100U;
    if (tx_pin != 0U && hal_gpio_config_output(tx_pin, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (rx_pin != 0U && hal_gpio_config_input(rx_pin, HAL_GPIO_PULLUP) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    handle->initialized = true;
    return HAL_OK;
}

/*
 * 反初始化红外驱动：发送引脚拉低（若已配置）并清除初始化标志。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM。
 */
int ir_remote_deinit(ir_remote_handle_t *handle)
{
    if (handle == NULL) { return (int)HAL_INVALID_PARAM; }
    if (handle->tx_pin != 0U) {
        (void)hal_gpio_write(handle->tx_pin, HAL_GPIO_LOW);
    }
    handle->initialized = false;
    return HAL_OK;
}
