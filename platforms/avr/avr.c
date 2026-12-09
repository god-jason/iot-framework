/*
 * AVR 平台实现（新 PORT 硬件抽象层），寄存器级，不依赖 HAL。
 *
 * 目标：ATmega328P @ 16 MHz（Arduino UNO 形态）。
 * GPIO 编码约定：HAL_PIN(port, pin) 中 port 0 -> PORTB，1 -> PORTC，
 * 2 -> PORTD；pin 为 0..7。逻辑端口号沿用了 STM32 风格的连续编号。
 *
 * 中断向量：本文件定义了 Timer0 溢出（毫秒时基）、Timer0/1/2 比较、
 * Timer1 输入捕获与 EXTI 分发所需的 ISR。若应用需要自定义这些向量，
 * 应关闭对应外设或修改本文件。
 */
#include "hal.h"

#ifndef F_CPU
#define F_CPU 16000000UL
#endif

#include <avr/io.h>
#include <avr/interrupt.h>
#include <avr/pgmspace.h>
#include <avr/sleep.h>
#include <avr/wdt.h>
#include <util/delay.h>

#include <string.h>

/* ---------------- 常量 ---------------- */
#define AVR_GPIO_PORT_COUNT     3U
#define AVR_FLASH_SIZE          32768UL
#define AVR_FLASH_PAGE_SIZE     128U
#define AVR_SRAM_SIZE           2048UL
#define AVR_DEVICE_MODEL        0x328U

#define AVR_EXTI_INT0           0U
#define AVR_EXTI_INT1           1U
#define AVR_EXTI_PCINT0         2U
#define AVR_EXTI_PCINT1         3U
#define AVR_EXTI_PCINT2         4U

/* ---------------- 毫秒时基 ---------------- */
volatile uint32_t g_avr_millis = 0U;

/*
 * ISR(TIMER0_OVF_vect)：Timer0 溢出中断，作为全局毫秒时基。
 * 触发条件：TCCR0B 预分频 clk/64，16 MHz 下约 1.024 ms 溢出一次。
 * 仅自增 volatile 共享计数器 g_avr_millis，供 avr_timeout() 等主循环代码读取；
 * 无返回值，上下文为中断，不应在此执行耗时操作。
 */
ISR(TIMER0_OVF_vect)
{
    g_avr_millis++;
}

/* ---------------- GPIO 寄存器表 ---------------- */
static volatile uint8_t *const s_ddr[AVR_GPIO_PORT_COUNT] = { &DDRB, &DDRC, &DDRD };
static volatile uint8_t *const s_port_reg[AVR_GPIO_PORT_COUNT] = { &PORTB, &PORTC, &PORTD };
static volatile uint8_t *const s_pin_reg[AVR_GPIO_PORT_COUNT] = { &PINB, &PINC, &PIND };

/* ---------------- EXTI 状态 ---------------- */
typedef struct {
    hal_exti_callback_t callback;
    void *user_data;
    uint16_t pin;
    hal_exti_trigger_e trigger;
    bool enabled;
} avr_exti_entry_t;

static avr_exti_entry_t s_exti[AVR_GPIO_PORT_COUNT][8];
static uint8_t s_pcint_last[AVR_GPIO_PORT_COUNT];

/* ---------------- 定时器占用表 ---------------- */
static hal_tim_t *s_tim_owner[3] = { NULL, NULL, NULL };
static hal_pwm_t *s_pwm_owner[3] = { NULL, NULL, NULL };

static hal_capture_t *s_capture_owner = NULL;
static volatile uint16_t s_capture_value = 0U;

/* ---------------- 软件 RTC ---------------- */
static hal_rtc_time_t s_rtc_base;
static uint32_t s_rtc_base_tick = 0U;
static bool s_rtc_valid = false;

/* ---------------- 软件 RNG ---------------- */
static uint32_t s_rng_state = 0x12345678UL;

/* ---------------- 通用辅助 ---------------- */
/*
 * avr_pin_valid：校验 HAL 引脚编码是否落在本平台 3 个端口、每口 8 位范围内。
 * pin：HAL_PIN(port, pin) 编码，port 取 0..2、pin 取 0..7。
 * 返回 true 表示合法，否则 false；主循环/中断上下文均可调用，无副作用。
 */
static bool avr_pin_valid(uint16_t pin)
{
    return (HAL_PIN_GET_PORT(pin) < AVR_GPIO_PORT_COUNT) &&
           (HAL_PIN_GET_INDEX(pin) < 8U);
}

/*
 * avr_base_init：把通用句柄从 RESET 置为 READY，并绑定实例指针。
 * base：通用句柄；instance：平台私有实例（AVR 传 NULL）。
 * 返回 HAL_OK；句柄已初始化则返回 HAL_ALREADY_INIT，不重复绑定。
 * 上下文：主循环；只改软件状态，不访问外设寄存器。
 */
static int avr_base_init(hal_handle_base_t *base, void *instance)
{
    if (base->state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    base->instance = instance;
    base->state = HAL_STATE_READY;
    base->error = HAL_OK;
    return HAL_OK;
}

/*
 * avr_base_check：检查通用句柄是否已初始化。
 * base：通用句柄。返回 HAL_OK 表示 READY，否则 HAL_NOT_READY。
 * 上下文：主循环；只读软件状态。
 */
static int avr_base_check(const hal_handle_base_t *base)
{
    return base->state != HAL_STATE_RESET ? HAL_OK : HAL_NOT_READY;
}

/*
 * avr_base_reset：把句柄复位为 RESET，清实例指针并置 error=HAL_ERROR。
 * base：通用句柄；无返回值；上下文：主循环。
 */
static void avr_base_reset(hal_handle_base_t *base)
{
    base->instance = NULL;
    base->state = HAL_STATE_RESET;
    base->error = HAL_ERROR;
}

/*
 * avr_timeout：基于 g_avr_millis 的无符号差值超时判断，可安全跨越 32 位回绕。
 * start：起始毫秒；timeout：超时毫秒，HAL_TIMEOUT_FOREVER 表示永不超时。
 * 返回 true 表示已超时；主循环上下文读取共享毫秒计数。
 */
static bool avr_timeout(uint32_t start, uint32_t timeout)
{
    if (timeout == HAL_TIMEOUT_FOREVER) {
        return false;
    }
    return (uint32_t)(g_avr_millis - start) >= timeout;
}

/* ---------------- Platform ---------------- */
/*
 * hal_init：平台初始化，配置 Timer0 作为毫秒时基。
 * 寄存器：TCCR0A=0 选普通模式；TCCR0B 置 CS01|CS00 选 clk/64（16 MHz 下
 * 溢出周期 1.024 ms）；TIMSK0 置 TOIE0 使能溢出中断。
 * 返回 HAL_OK；上下文：主循环，应在全局中断使能前调用。
 */
int hal_init(void)
{
    /* Timer0：clk/64，溢出周期 1.024 ms（16 MHz），作为毫秒时基。 */
    TCCR0A = 0U;
    TCCR0B = (uint8_t)((1U << CS01) | (1U << CS00));
    TIMSK0 |= (uint8_t)(1U << TOIE0);
    s_rng_state = 0x12345678UL ^ (uint32_t)g_avr_millis;
    return HAL_OK;
}

/*
 * hal_deinit：关闭毫秒时基中断。清 TIMSK0 的 TOIE0 位，Timer0 计数继续但不再进中断。
 * 返回 HAL_OK；上下文：主循环。
 */
int hal_deinit(void)
{
    TIMSK0 &= (uint8_t)~(1U << TOIE0);
    return HAL_OK;
}

/*
 * hal_get_info：填充 MCU 型号、主频与存储容量信息。
 * info：输出结构；为 NULL 返回 HAL_INVALID_PARAM。
 * 返回 HAL_OK；AVR 单一时钟域，各总线时钟均填 F_CPU；上下文：主循环。
 */
int hal_get_info(hal_mcu_info_t *info)
{
    if (info == NULL) {
        return HAL_INVALID_PARAM;
    }
    memset(info, 0, sizeof(*info));
    info->family = HAL_MCU_AVR;
    info->model = AVR_DEVICE_MODEL;
    info->revision = 0U;
    info->core_clock = (uint32_t)F_CPU;
    info->ahb_clock = (uint32_t)F_CPU;
    info->apb1_clock = (uint32_t)F_CPU;
    info->apb2_clock = (uint32_t)F_CPU;
    info->flash_size = AVR_FLASH_SIZE;
    info->sram_size = AVR_SRAM_SIZE;
    return HAL_OK;
}

/* ---------------- 时钟 ---------------- */
/*
 * hal_clock_init：时钟配置桩。ATmega328P 的时钟源与分频由熔丝位/CKDIV 决定，
 * 运行时不可重配；仅校验 config 非空后返回 HAL_OK；上下文：主循环。
 */
int hal_clock_init(const hal_clock_config_t *config)
{
    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    /* ATmega328P 时钟由熔丝位/CKDIV 决定，运行时不可重配。 */
    return HAL_OK;
}

/*
 * hal_clock_get_frequency：返回 F_CPU；bus 参数被忽略（HAL_UNUSED）；主循环调用。
 */
uint32_t hal_clock_get_frequency(hal_clock_bus_e bus)
{
    HAL_UNUSED(bus);
    return (uint32_t)F_CPU;
}

/*
 * hal_clock_enable：AVR 无独立外设时钟门控；peripheral 非空返回 HAL_OK，
 * NULL 返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_clock_enable(void *peripheral)
{
    return (peripheral == NULL) ? HAL_INVALID_PARAM : HAL_OK;
}

/*
 * hal_clock_disable：AVR 无独立外设时钟门控；peripheral 非空返回 HAL_OK，
 * NULL 返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_clock_disable(void *peripheral)
{
    return (peripheral == NULL) ? HAL_INVALID_PARAM : HAL_OK;
}

/* ---------------- 引脚复用 ---------------- */
/*
 * hal_pin_init：按引脚复用表把引脚初始化为输入。
 * 寄存器：DDRx 清对应位（输入），PORTx 清对应位（关闭内部上拉）。
 * HAL_PIN_FUNCTION_AF 返回 HAL_NOT_SUPPORTED（AVR 复用功能引脚固定）。
 * 返回 HAL_OK/HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_pin_init(const hal_pin_config_t *config)
{
    uint8_t port;
    uint8_t bit;

    if (config == NULL || !avr_pin_valid(config->pin)) {
        return HAL_INVALID_PARAM;
    }
    if (config->function == HAL_PIN_FUNCTION_AF) {
        /* AVR 复用功能固定在特定引脚，不支持任意映射。 */
        return HAL_NOT_SUPPORTED;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(config->pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(config->pin);
    *s_ddr[port] &= (uint8_t)~(1U << bit);
    *s_port_reg[port] &= (uint8_t)~(1U << bit);
    return HAL_OK;
}

/*
 * hal_pin_deinit：把引脚恢复为高阻输入（清 DDRx 与 PORTx 对应位）。
 * pin：HAL 引脚编码；非法返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_pin_deinit(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    *s_ddr[port] &= (uint8_t)~(1U << bit);
    *s_port_reg[port] &= (uint8_t)~(1U << bit);
    return HAL_OK;
}

/* ---------------- GPIO ---------------- */
/*
 * hal_gpio_init：按模式配置 GPIO 方向与输出/上拉。
 * 寄存器：OUTPUT 置 DDRx 位并按 initial_level 写 PORTx；INPUT 清 DDRx 位，
 * 上拉时置 PORTx（AVR 内部上拉由 PORT=1 使能）；ANALOG 清 DDRx/PORTx。
 * HAL_GPIO_MODE_AF 返回 HAL_NOT_SUPPORTED；非法参数返回 HAL_INVALID_PARAM。
 * 上下文：主循环。
 */
int hal_gpio_init(uint16_t pin, const hal_gpio_config_t *config)
{
    uint8_t port;
    uint8_t bit;

    if (config == NULL || !avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);

    switch (config->mode) {
    case HAL_GPIO_MODE_OUTPUT:
        *s_ddr[port] |= (uint8_t)(1U << bit);
        if (config->initial_level == HAL_GPIO_HIGH) {
            *s_port_reg[port] |= (uint8_t)(1U << bit);
        } else {
            *s_port_reg[port] &= (uint8_t)~(1U << bit);
        }
        break;
    case HAL_GPIO_MODE_INPUT:
        *s_ddr[port] &= (uint8_t)~(1U << bit);
        if (config->pull == HAL_GPIO_PULLUP) {
            *s_port_reg[port] |= (uint8_t)(1U << bit);
        } else {
            *s_port_reg[port] &= (uint8_t)~(1U << bit);
        }
        break;
    case HAL_GPIO_MODE_ANALOG:
        *s_ddr[port] &= (uint8_t)~(1U << bit);
        *s_port_reg[port] &= (uint8_t)~(1U << bit);
        break;
    case HAL_GPIO_MODE_AF:
    default:
        return HAL_NOT_SUPPORTED;
    }
    return HAL_OK;
}

/*
 * hal_gpio_deinit：GPIO 去初始化，等价于 hal_pin_deinit（恢复高阻输入）。
 */
int hal_gpio_deinit(uint16_t pin)
{
    return hal_pin_deinit(pin);
}

/*
 * hal_gpio_write：写输出电平，置/清 PORTx 对应位（高/低）。
 * level 非 HAL_GPIO_HIGH 时一律按低电平处理；非法引脚返回 HAL_INVALID_PARAM。
 * 上下文：主循环。
 */
int hal_gpio_write(uint16_t pin, hal_gpio_level_e level)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    if (level == HAL_GPIO_HIGH) {
        *s_port_reg[port] |= (uint8_t)(1U << bit);
    } else {
        *s_port_reg[port] &= (uint8_t)~(1U << bit);
    }
    return HAL_OK;
}

/*
 * hal_gpio_read：读取引脚实际电平，读 PINx 寄存器对应位（不受 DDR 方向影响）。
 * level：输出指针，NULL 返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_gpio_read(uint16_t pin, hal_gpio_level_e *level)
{
    uint8_t port;
    uint8_t bit;

    if (level == NULL || !avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    *level = ((*s_pin_reg[port] & (uint8_t)(1U << bit)) != 0U) ? HAL_GPIO_HIGH
                                                               : HAL_GPIO_LOW;
    return HAL_OK;
}

/*
 * hal_gpio_toggle：翻转输出电平。向 PINx 对应位写 1 会翻转 PORTx 同位（AVR 特性），
 * 只影响目标引脚；非法编码返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_gpio_toggle(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    *s_pin_reg[port] = (uint8_t)(1U << bit);   /* 写 PINx 翻转 */
    return HAL_OK;
}

/*
 * hal_gpio_set：输出高电平，内部调用 hal_gpio_write(HAL_GPIO_HIGH)。
 */
int hal_gpio_set(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_HIGH);
}

/*
 * hal_gpio_reset：输出低电平，内部调用 hal_gpio_write(HAL_GPIO_LOW)。
 */
int hal_gpio_reset(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_LOW);
}

/* ---------------- EXTI ---------------- */
/*
 * avr_exti_apply_int：设置 INT0/INT1 的触发沿。
 * 寄存器 EICRA：ISCx1:ISCx0 = 11 上升沿、10 下降沿、01 任意沿、00 低电平；
 * line=0 改 INT0 的 bit[1:0]，line=1 改 INT1 的 bit[3:2]，先清后写。
 * 无返回值；上下文：主循环（hal_exti_init 内）。
 */
static void avr_exti_apply_int(uint8_t line, hal_exti_trigger_e trigger)
{
    uint8_t isc;

    switch (trigger) {
    case HAL_EXTI_RISING:  isc = 0x03U; break;
    case HAL_EXTI_FALLING: isc = 0x02U; break;
    case HAL_EXTI_BOTH:    isc = 0x01U; break;
    default:                isc = 0x00U; break;
    }
    if (line == 0U) {
        EICRA = (uint8_t)((EICRA & 0xFCU) | isc);
    } else {
        EICRA = (uint8_t)((EICRA & 0xF3U) | (uint8_t)(isc << 2));
    }
}

/*
 * hal_exti_init：登记 EXTI 回调并配置硬件中断源。
 * INT0(PD2)/INT1(PD3)：avr_exti_apply_int 设触发沿，EIMSK 置 INTx 使能，
 * 写 EIFR 的 INTFx 清挂起标志（写 1 清零）。
 * 其它引脚走引脚变化中断：置 PCMSKx 对应位，把 PINx 快照存入 s_pcint_last，
 * 写 PCIFR 清挂起、PCICR 置位使能分组。
 * 返回 HAL_OK/HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_exti_init(uint16_t pin, const hal_exti_config_t *config)
{
    uint8_t port;
    uint8_t bit;
    uint8_t group;

    if (config == NULL || !avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);

    s_exti[port][bit].callback = config->callback;
    s_exti[port][bit].user_data = config->user_data;
    s_exti[port][bit].pin = pin;
    s_exti[port][bit].trigger = config->trigger;
    s_exti[port][bit].enabled = true;

    if (port == 2U && bit == 2U) {              /* INT0 */
        avr_exti_apply_int(0U, config->trigger);
        EIMSK |= (uint8_t)(1U << INT0);
        EIFR = (uint8_t)(1U << INTF0);
    } else if (port == 2U && bit == 3U) {       /* INT1 */
        avr_exti_apply_int(1U, config->trigger);
        EIMSK |= (uint8_t)(1U << INT1);
        EIFR = (uint8_t)(1U << INTF1);
    } else {
        group = port;
        if (group == 0U) {
            PCMSK0 |= (uint8_t)(1U << bit);
        } else if (group == 1U) {
            PCMSK1 |= (uint8_t)(1U << bit);
        } else {
            PCMSK2 |= (uint8_t)(1U << bit);
        }
        s_pcint_last[port] = *s_pin_reg[port];
        PCIFR = (uint8_t)(1U << group);
        PCICR |= (uint8_t)(1U << group);
    }
    return HAL_OK;
}

/*
 * hal_exti_enable：重新使能已登记的 EXTI 线；未 init 时返回 HAL_NOT_READY。
 * INT0/INT1 置 EIMSK 位；PCINT 置 PCMSKx 位、刷新 s_pcint_last 快照并置 PCICR。
 * 上下文：主循环。
 */
int hal_exti_enable(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    if (!s_exti[port][bit].enabled) {
        return HAL_NOT_READY;
    }
    if (port == 2U && bit == 2U) {
        EIMSK |= (uint8_t)(1U << INT0);
    } else if (port == 2U && bit == 3U) {
        EIMSK |= (uint8_t)(1U << INT1);
    } else {
        if (port == 0U) {
            PCMSK0 |= (uint8_t)(1U << bit);
        } else if (port == 1U) {
            PCMSK1 |= (uint8_t)(1U << bit);
        } else {
            PCMSK2 |= (uint8_t)(1U << bit);
        }
        s_pcint_last[port] = *s_pin_reg[port];
        PCICR |= (uint8_t)(1U << port);
    }
    return HAL_OK;
}

/*
 * hal_exti_disable：关闭 EXTI 使能位（清 EIMSK 的 INTx 或 PCMSKx 对应位），
 * 保留回调登记便于再次 enable；上下文：主循环。
 */
int hal_exti_disable(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    if (port == 2U && bit == 2U) {
        EIMSK &= (uint8_t)~(1U << INT0);
    } else if (port == 2U && bit == 3U) {
        EIMSK &= (uint8_t)~(1U << INT1);
    } else {
        if (port == 0U) {
            PCMSK0 &= (uint8_t)~(1U << bit);
        } else if (port == 1U) {
            PCMSK1 &= (uint8_t)~(1U << bit);
        } else {
            PCMSK2 &= (uint8_t)~(1U << bit);
        }
    }
    return HAL_OK;
}

/*
 * hal_exti_clear：清除挂起标志。写 EIFR 的 INTFx 或 PCIFR 的分组位为 1 清零。
 * 上下文：主循环或中断中均可调用。
 */
int hal_exti_clear(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    if (port == 2U && bit == 2U) {
        EIFR = (uint8_t)(1U << INTF0);
    } else if (port == 2U && bit == 3U) {
        EIFR = (uint8_t)(1U << INTF1);
    } else {
        PCIFR = (uint8_t)(1U << port);
    }
    return HAL_OK;
}

/*
 * hal_exti_deinit：关闭中断并注销回调（清 callback/user_data/enabled）。
 * 上下文：主循环，调用前应确保该线不再触发。
 */
int hal_exti_deinit(uint16_t pin)
{
    uint8_t port;
    uint8_t bit;

    if (!avr_pin_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    port = (uint8_t)HAL_PIN_GET_PORT(pin);
    bit = (uint8_t)HAL_PIN_GET_INDEX(pin);
    (void)hal_exti_disable(pin);
    s_exti[port][bit].callback = NULL;
    s_exti[port][bit].user_data = NULL;
    s_exti[port][bit].enabled = false;
    return HAL_OK;
}

/*
 * ros_avr_exti_irq：EXTI 中断分发入口，由应用 ISR 调用（本文件未定义 INT/PCINT ISR）。
 * vector：AVR_EXTI_INT0/INT1/PCINT0..2。INT 分支直接回调登记项；
 * PCINT 分支用 PINx ^ s_pcint_last 求得变化位，更新快照后逐位回调。
 * 上下文：中断，回调须短小；s_pcint_last 在 init/enable 中由主循环写，
 * 与中断存在竞争，初始化后应避免并发重配。
 */
/*
 * vector: 0=INT0, 1=INT1, 2=PCINT0, 3=PCINT1, 4=PCINT2。
 * 由应用 ISR 调用，例如：
 *   ISR(INT0_vect) { ros_avr_exti_irq(0); }
 *   ISR(PCINT0_vect) { ros_avr_exti_irq(2); }
 */
void ros_avr_exti_irq(uint8_t vector)
{
    uint8_t port;
    uint8_t bit;

    if (vector == AVR_EXTI_INT0) {
        if (s_exti[2][2].callback != NULL) {
            s_exti[2][2].callback(s_exti[2][2].pin, s_exti[2][2].user_data);
        }
        return;
    }
    if (vector == AVR_EXTI_INT1) {
        if (s_exti[2][3].callback != NULL) {
            s_exti[2][3].callback(s_exti[2][3].pin, s_exti[2][3].user_data);
        }
        return;
    }
    if (vector >= AVR_EXTI_PCINT0 && vector <= AVR_EXTI_PCINT2) {
        uint8_t changed;

        port = (uint8_t)(vector - AVR_EXTI_PCINT0);
        changed = (uint8_t)(*s_pin_reg[port] ^ s_pcint_last[port]);
        s_pcint_last[port] = *s_pin_reg[port];
        for (bit = 0U; bit < 8U; bit++) {
            if ((changed & (uint8_t)(1U << bit)) != 0U &&
                s_exti[port][bit].callback != NULL) {
                s_exti[port][bit].callback(s_exti[port][bit].pin,
                                           s_exti[port][bit].user_data);
            }
        }
    }
}

/* ---------------- UART0 ---------------- */
/*
 * hal_uart_init：初始化 UART0（AVR 仅一路，id 必须为 0）。
 * 寄存器：普通模式 UBRR=F_CPU/(16*baud)-1；过采样模式置 UCSR0A 的 U2X0 且
 * UBRR=F_CPU/(8*baud)-1；UBRR>4095 视为非法。UCSR0C 配 UCSZ01/00（7/8/9 位，
 * 9 位还需 UCSR0B 的 UCSZ02）、UPM01/00（奇偶）、USBS0（2 停止位）；
 * UCSR0B 置 TXEN0/RXEN0 使能收发。
 * 返回 HAL_OK/HAL_ALREADY_INIT/HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_uart_init(hal_uart_t *handle, const hal_uart_config_t *config)
{
    uint32_t ubrr;
    uint8_t ucsrc = 0U;
    uint8_t ucsrb = 0U;

    if (handle == NULL || config == NULL || config->baudrate == 0U) {
        return HAL_INVALID_PARAM;
    }
    if (config->id != 0U) {
        return HAL_NOT_SUPPORTED;   /* AVR 仅有一路 UART */
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (config->oversampling) {
        ubrr = (uint32_t)(F_CPU / (8UL * config->baudrate));
        if (ubrr > 0U) {
            ubrr--;
        }
        UCSR0A = (uint8_t)(1U << U2X0);
    } else {
        ubrr = (uint32_t)(F_CPU / (16UL * config->baudrate));
        if (ubrr > 0U) {
            ubrr--;
        }
        UCSR0A = 0U;
    }
    if (ubrr > 4095UL) {
        return HAL_INVALID_PARAM;
    }
    UBRR0H = (uint8_t)(ubrr >> 8);
    UBRR0L = (uint8_t)(ubrr & 0xFFU);

    switch (config->word_length) {
    case HAL_UART_WORD_7BIT:
        ucsrc |= (uint8_t)(1U << UCSZ01);
        break;
    case HAL_UART_WORD_9BIT:
        ucsrc |= (uint8_t)((1U << UCSZ01) | (1U << UCSZ00));
        ucsrb |= (uint8_t)(1U << UCSZ02);
        break;
    default:
        ucsrc |= (uint8_t)((1U << UCSZ01) | (1U << UCSZ00));
        break;
    }
    if (config->parity == HAL_UART_PARITY_EVEN) {
        ucsrc |= (uint8_t)(1U << UPM01);
    } else if (config->parity == HAL_UART_PARITY_ODD) {
        ucsrc |= (uint8_t)((1U << UPM01) | (1U << UPM00));
    }
    if (config->stop_bits == HAL_UART_STOP_2) {
        ucsrc |= (uint8_t)(1U << USBS0);
    }
    if (config->mode == HAL_UART_MODE_TX || config->mode == HAL_UART_MODE_TX_RX) {
        ucsrb |= (uint8_t)(1U << TXEN0);
    }
    if (config->mode == HAL_UART_MODE_RX || config->mode == HAL_UART_MODE_TX_RX) {
        ucsrb |= (uint8_t)(1U << RXEN0);
    }
    UCSR0C = ucsrc;
    UCSR0B = ucsrb;

    handle->config = *config;
    handle->tx_dma = NULL;
    handle->rx_dma = NULL;
    handle->callback = NULL;
    handle->user_data = NULL;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_uart_deinit：写 UCSR0B=0 关闭收发器，并复位通用句柄；上下文：主循环。
 */
int hal_uart_deinit(hal_uart_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    UCSR0B = 0U;
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_uart_transmit：轮询发送。每字节等待 UCSR0A 的 UDRE0（发送数据寄存器空）
 * 后写 UDR0；超时（timeout=0 视为 1 ms）置 base.error=HAL_TIMEOUT 并返回。
 * 返回 HAL_OK 或 HAL_TIMEOUT；上下文：主循环，阻塞式。
 */
int hal_uart_transmit(hal_uart_t *handle, const uint8_t *data,
                                 size_t length, uint32_t timeout)
{
    size_t i;
    uint32_t start;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    start = g_avr_millis;
    for (i = 0U; i < length; i++) {
        while ((UCSR0A & (uint8_t)(1U << UDRE0)) == 0U) {
            if (avr_timeout(start, (timeout == 0U) ? 1U : timeout)) {
                handle->base.error = HAL_TIMEOUT;
                return HAL_TIMEOUT;
            }
        }
        UDR0 = data[i];
    }
    return HAL_OK;
}

/*
 * hal_uart_receive：轮询接收。等待 UCSR0A 的 RXC0（接收完成）后读 UDR0。
 * 已收到部分数据（i>0）立即返回，不再等待后续；timeout==HAL_TIMEOUT_NONE 时
 * 非阻塞返回 0；超时返回 0。
 * 返回实际接收字节数；上下文：主循环。
 */
int hal_uart_receive(hal_uart_t *handle, uint8_t *data,
                                size_t length, uint32_t timeout)
{
    size_t i;
    uint32_t start;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    start = g_avr_millis;
    for (i = 0U; i < length; i++) {
        while ((UCSR0A & (uint8_t)(1U << RXC0)) == 0U) {
            if (i > 0U) {
                return (int)i;          /* 已有数据：不再等后续字节 */
            }
            if (timeout == HAL_TIMEOUT_NONE) {
                return 0;               /* 非阻塞：当前无数据 */
            }
            if (avr_timeout(start, timeout)) {
                return 0;               /* 超时：没等到首字节 */
            }
        }
        data[i] = UDR0;
    }
    return (int)i;
}

/*
 * hal_uart_transmit_it：中断发送未实现（无发送缓冲区），返回 HAL_NOT_SUPPORTED。
 * 句柄 NULL 返回 HAL_INVALID_PARAM，未初始化返回 HAL_NOT_READY。
 */
int hal_uart_transmit_it(hal_uart_t *handle, const uint8_t *data,
                                    size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_uart_receive_it：中断接收未实现，参数未使用，返回 HAL_NOT_SUPPORTED。
 * 句柄 NULL 返回 HAL_INVALID_PARAM，未初始化返回 HAL_NOT_READY。
 */
int hal_uart_receive_it(hal_uart_t *handle, uint8_t *data,
                                   size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_uart_transmit_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 * 句柄 NULL 返回 HAL_INVALID_PARAM，未初始化返回 HAL_NOT_READY。
 */
int hal_uart_transmit_dma(hal_uart_t *handle, const uint8_t *data,
                                     size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_uart_receive_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 * 句柄 NULL 返回 HAL_INVALID_PARAM，未初始化返回 HAL_NOT_READY。
 */
int hal_uart_receive_dma(hal_uart_t *handle, uint8_t *data,
                                    size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_uart_receive_to_idle：AVR 无空闲线检测，参数未使用，返回 HAL_NOT_SUPPORTED。
 * 句柄 NULL 返回 HAL_INVALID_PARAM，未初始化返回 HAL_NOT_READY。
 */
int hal_uart_receive_to_idle(hal_uart_t *handle, uint8_t *data,
                                        size_t length, hal_transfer_mode_e mode)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(mode);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_uart_get_rx_count：返回可读字节数。无 FIFO，仅按 UCSR0A 的 RXC0 返回 0 或 1。
 * 未初始化返回 0；上下文：主循环。
 */
size_t hal_uart_get_rx_count(hal_uart_t *handle)
{
    if (handle == NULL || handle->base.state == HAL_STATE_RESET) {
        return 0U;
    }
    return ((UCSR0A & (uint8_t)(1U << RXC0)) != 0U) ? 1U : 0U;
}

/*
 * hal_uart_abort_tx：AVR 无 DMA/中断发送队列，仅把句柄状态置回 READY。
 * 返回 HAL_OK；上下文：主循环。
 */
int hal_uart_abort_tx(hal_uart_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * hal_uart_abort_rx：无接收队列可取消，委托 hal_uart_abort_tx。
 */
int hal_uart_abort_rx(hal_uart_t *handle)
{
    return hal_uart_abort_tx(handle);
}

/*
 * hal_uart_abort：中止收发，委托 hal_uart_abort_tx。
 */
int hal_uart_abort(hal_uart_t *handle)
{
    return hal_uart_abort_tx(handle);
}

/*
 * hal_uart_get_state：返回句柄状态；NULL 返回 HAL_STATE_RESET。
 */
hal_state_e hal_uart_get_state(hal_uart_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}

/*
 * hal_uart_get_error：返回最近一次错误码；NULL 返回 HAL_INVALID_PARAM。
 */
int hal_uart_get_error(hal_uart_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return handle->base.error;
}

/*
 * hal_uart_register_callback：登记回调与用户数据（AVR 实现不触发，仅保存）。
 * 未初始化返回 HAL_NOT_READY；上下文：主循环。
 */
int hal_uart_register_callback(hal_uart_t *handle,
                                          hal_uart_callback_t callback, void *user_data)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    handle->callback = callback;
    handle->user_data = user_data;
    return HAL_OK;
}

/* ---------------- SPI ---------------- */
/*
 * avr_spi_clock_bits：由波特率反查 SPI 时钟分频。
 * 在 {2,4,8,16,32,64,128} 中取第一个 >= F_CPU/baudrate 的档位；
 * 输出 *double_speed 表示需置 SPSR 的 SPI2X；返回 SPCR 的 SPR1:SPR0 值（0..3）。
 * baudrate=0 时返回 0。
 */
static uint8_t avr_spi_clock_bits(uint32_t baudrate, bool *double_speed)
{
    static const uint16_t divisors[] = { 2U, 4U, 8U, 16U, 32U, 64U, 128U };
    uint32_t required;
    uint8_t i;

    *double_speed = false;
    if (baudrate == 0U) {
        return 0U;
    }
    required = (uint32_t)F_CPU / baudrate;
    for (i = 0U; i < 7U; i++) {
        if (divisors[i] >= required) {
            switch (i) {
            case 0U: *double_speed = true;  return 0U;  /* /2  */
            case 1U: *double_speed = false; return 0U;  /* /4  */
            case 2U: *double_speed = true;  return 1U;  /* /8  */
            case 3U: *double_speed = false; return 1U;  /* /16 */
            case 4U: *double_speed = true;  return 2U;  /* /32 */
            case 5U: *double_speed = false; return 2U;  /* /64 */
            default: *double_speed = false; return 3U;  /* /128 */
            }
        }
    }
    return 3U;
}

/*
 * avr_spi_apply_clock：运行期更新 SPI 时钟。清并写 SPCR 的 SPR1/SPR0，
 * 依 double_speed 置/清 SPSR 的 SPI2X（与 SPR 组合决定实际分频）；无返回值。
 */
static void avr_spi_apply_clock(uint32_t baudrate)
{
    bool double_speed = false;
    uint8_t spr = avr_spi_clock_bits(baudrate, &double_speed);

    SPCR = (uint8_t)((SPCR & (uint8_t)~((1U << SPR1) | (1U << SPR0))) |
                     (uint8_t)(spr << SPR0));
    if (double_speed) {
        SPSR |= (uint8_t)(1U << SPI2X);
    } else {
        SPSR &= (uint8_t)~(1U << SPI2X);
    }
}

/*
 * avr_spi_wait：等待一次传输完成（SPSR 的 SPIF 置位）。
 * start：起始毫秒；timeout：超时毫秒（0 视为 1）。
 * 返回 HAL_OK 或 HAL_TIMEOUT；上下文：主循环，阻塞轮询。
 */
static int avr_spi_wait(uint32_t start, uint32_t timeout)
{
    while ((SPSR & (uint8_t)(1U << SPIF)) == 0U) {
        if (avr_timeout(start, (timeout == 0U) ? 1U : timeout)) {
            return HAL_TIMEOUT;
        }
    }
    return HAL_OK;
}

/*
 * hal_spi_init：初始化 SPI0（AVR 仅一路，仅支持 8 位，id 必须为 0）。
 * 主机：置 PB3(MOSI)/PB5(SCK)/PB2(SS) 为输出并拉高 SS，SPCR 置 MSTR 与 SPR 分频；
 * 从机：PB4(MISO) 输出、其余输入、MSTR=0。
 * CPOL/CPHA 配时钟极性与相位，DORD 选 LSB 先行；最后读 SPSR/SPDR 清残留标志。
 * 返回 HAL_OK/HAL_ALREADY_INIT/HAL_NOT_SUPPORTED；上下文：主循环。
 */
int hal_spi_init(hal_spi_t *handle, const hal_spi_config_t *config)
{
    uint8_t spcr = (uint8_t)(1U << SPE);
    bool double_speed = false;
    uint8_t spr;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->data_bits != 8U) {
        return HAL_NOT_SUPPORTED;
    }
    if (config->id != 0U) {
        return HAL_NOT_SUPPORTED;   /* AVR 仅有一路 SPI */
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (config->mode == HAL_SPI_MODE_MASTER) {
        DDRB |= (uint8_t)((1U << PB3) | (1U << PB5) | (1U << PB2));
        PORTB |= (uint8_t)(1U << PB2);          /* SS 保持高 */
        spcr |= (uint8_t)(1U << MSTR);
        spr = avr_spi_clock_bits(config->baudrate, &double_speed);
        spcr |= (uint8_t)(spr << SPR0);
    } else {
        DDRB |= (uint8_t)(1U << PB4);           /* MISO 输出 */
        DDRB &= (uint8_t)~((1U << PB3) | (1U << PB5));
        spcr &= (uint8_t)~(1U << MSTR);
    }
    if (config->cpol == HAL_SPI_CPOL_HIGH) {
        spcr |= (uint8_t)(1U << CPOL);
    }
    if (config->cpha == HAL_SPI_CPHA_2EDGE) {
        spcr |= (uint8_t)(1U << CPHA);
    }
    if (config->bit_order == HAL_SPI_BITORDER_LSB) {
        spcr |= (uint8_t)(1U << DORD);
    }
    SPCR = spcr;
    if (double_speed) {
        SPSR |= (uint8_t)(1U << SPI2X);
    } else {
        SPSR &= (uint8_t)~(1U << SPI2X);
    }
    (void)SPSR;
    (void)SPDR;

    handle->config = *config;
    handle->tx_dma = NULL;
    handle->rx_dma = NULL;
    handle->callback = NULL;
    handle->user_data = NULL;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_spi_deinit：清 SPCR 的 SPE 关闭 SPI，并复位句柄；上下文：主循环。
 */
int hal_spi_deinit(hal_spi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    SPCR &= (uint8_t)~(1U << SPE);
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_spi_transmit：逐字节写 SPDR（写即启动时钟），等待 SPIF 后读 SPSR/SPDR 清标志。
 * 返回 HAL_OK 或超时状态；上下文：主循环，阻塞发送。
 */
int hal_spi_transmit(hal_spi_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    const uint8_t *source = (const uint8_t *)data;
    size_t i;
    uint32_t start;
    int status;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    start = g_avr_millis;
    for (i = 0U; i < length; i++) {
        SPDR = source[i];
        status = avr_spi_wait(start, timeout);
        if (status != HAL_OK) {
            return status;
        }
        (void)SPSR;
        (void)SPDR;
    }
    return HAL_OK;
}

/*
 * hal_spi_receive：逐字节发送 0xFF 产生时钟，等待 SPIF 后读 SPDR 存入缓冲区。
 * 返回 HAL_OK 或超时状态；上下文：主循环，阻塞接收。
 */
int hal_spi_receive(hal_spi_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    uint8_t *dest = (uint8_t *)data;
    size_t i;
    uint32_t start;
    int status;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    start = g_avr_millis;
    for (i = 0U; i < length; i++) {
        SPDR = 0xFFU;
        status = avr_spi_wait(start, timeout);
        if (status != HAL_OK) {
            return status;
        }
        dest[i] = SPDR;
    }
    return HAL_OK;
}

/*
 * hal_spi_transfer：全双工同步传输，写 SPDR 后等待 SPIF，再把收到的字节写入 rx 缓冲。
 * 返回 HAL_OK 或超时状态；上下文：主循环，阻塞传输。
 */
int hal_spi_transfer(hal_spi_t *handle, const void *tx_data,
                                void *rx_data, size_t length, uint32_t timeout)
{
    const uint8_t *source = (const uint8_t *)tx_data;
    uint8_t *dest = (uint8_t *)rx_data;
    size_t i;
    uint32_t start;
    int status;

    if (handle == NULL || tx_data == NULL || rx_data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    start = g_avr_millis;
    for (i = 0U; i < length; i++) {
        SPDR = source[i];
        status = avr_spi_wait(start, timeout);
        if (status != HAL_OK) {
            return status;
        }
        dest[i] = SPDR;
    }
    return HAL_OK;
}

/*
 * hal_spi_transmit_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_spi_transmit_dma(hal_spi_t *handle, const void *data,
                                    size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_spi_receive_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_spi_receive_dma(hal_spi_t *handle, void *data,
                                   size_t length)
{
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_spi_transfer_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_spi_transfer_dma(hal_spi_t *handle, const void *tx_data,
                                    void *rx_data, size_t length)
{
    HAL_UNUSED(tx_data);
    HAL_UNUSED(rx_data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_spi_set_speed：运行期修改 SPI 时钟，重算 SPR/SPI2X 并更新 config。
 * baudrate=0 返回 HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_spi_set_speed(hal_spi_t *handle, uint32_t baudrate)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (baudrate == 0U) {
        return HAL_INVALID_PARAM;
    }
    avr_spi_apply_clock(baudrate);
    handle->config.baudrate = baudrate;
    return HAL_OK;
}

/*
 * hal_spi_abort：清 SPE 中止传输并把状态置回 READY（未重新使能 SPI）。
 * 返回 HAL_OK；上下文：主循环。
 */
int hal_spi_abort(hal_spi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    SPCR &= (uint8_t)~(1U << SPE);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * hal_spi_get_state：返回句柄状态；NULL 返回 HAL_STATE_RESET。
 */
hal_state_e hal_spi_get_state(hal_spi_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}

/* ---------------- I2C（TWI） ---------------- */
/*
 * avr_i2c_wait：等待 TWI 操作完成（TWCR 的 TWINT 置位）。
 * status 非 NULL 时输出 TWSR & 0xF8（去掉预分频位的状态码）。
 * 返回 HAL_OK/HAL_TIMEOUT；上下文：主循环轮询，timeout=0 视为 1 ms。
 */
static int avr_i2c_wait(uint32_t timeout, uint8_t *status)
{
    uint32_t start = g_avr_millis;
    uint32_t effective = (timeout == 0U) ? 1U : timeout;

    while ((TWCR & (uint8_t)(1U << TWINT)) == 0U) {
        if (avr_timeout(start, effective)) {
            return HAL_TIMEOUT;
        }
    }
    if (status != NULL) {
        *status = (uint8_t)(TWSR & 0xF8U);
    }
    return HAL_OK;
}

/*
 * avr_i2c_start：发送（重复）START。TWCR 同时置 TWINT（清标志并启动）、
 * TWSTA（START）与 TWEN（使能 TWI），随后等待 TWINT。返回 HAL_OK/超时。
 */
static int avr_i2c_start(uint32_t timeout, uint8_t *status)
{
    TWCR = (uint8_t)((1U << TWINT) | (1U << TWSTA) | (1U << TWEN));
    return avr_i2c_wait(timeout, status);
}

/*
 * avr_i2c_stop：发送 STOP。TWCR 置 TWINT|TWSTO|TWEN，TWSTO 由硬件自动清除；
 * 不等待完成，无返回值。
 */
static void avr_i2c_stop(void)
{
    TWCR = (uint8_t)((1U << TWINT) | (1U << TWSTO) | (1U << TWEN));
}

/*
 * avr_i2c_write：发送 1 字节并校验应答状态。
 * 先写 TWDR，再置 TWINT|TWEN 启动；等待后用 TWSR&0xF8 与 expect 比较
 * （SLA+W 成功 0x18、数据 ACK 0x28），不匹配返回 HAL_ERROR。
 * 返回 HAL_OK/HAL_ERROR/HAL_TIMEOUT；上下文：主循环。
 */
static int avr_i2c_write(uint8_t byte, uint8_t expect, uint32_t timeout)
{
    uint8_t status = 0U;
    int result;

    TWDR = byte;
    TWCR = (uint8_t)((1U << TWINT) | (1U << TWEN));
    result = avr_i2c_wait(timeout, &status);
    if (result != HAL_OK) {
        return result;
    }
    return (status == expect) ? HAL_OK : HAL_ERROR;
}

/*
 * avr_i2c_read：接收 1 字节。TWCR 置 TWINT|TWEN 并按 ack 置 TWEA（1=回 ACK）。
 * 状态需为 0x50（数据+ACK）或 0x58（数据+NACK），否则 HAL_ERROR；
 * 成功后 *byte 取 TWDR。返回 HAL_OK/HAL_ERROR/HAL_TIMEOUT。
 */
static int avr_i2c_read(uint8_t *byte, bool ack, uint32_t timeout)
{
    uint8_t status = 0U;
    int result;

    TWCR = (uint8_t)((1U << TWINT) | (1U << TWEN) | (ack ? (1U << TWEA) : 0U));
    result = avr_i2c_wait(timeout, &status);
    if (result != HAL_OK) {
        return result;
    }
    *byte = TWDR;
    if (ack && status != 0x50U) {
        return HAL_ERROR;
    }
    if (!ack && status != 0x58U) {
        return HAL_ERROR;
    }
    return HAL_OK;
}

/*
 * hal_i2c_init：初始化 TWI（AVR 仅一路，id 必须为 0，仅支持 7 位地址）。
 * 速率：100 kHz 或 400 kHz（FAST）；TWBR=(F_CPU/SCL-16)/2，限制在 10..255。
 * 寄存器：TWSR=0（预分频 1），TWBR 写分频值，TWCR 置 TWEN 使能。
 * 返回 HAL_OK/HAL_ALREADY_INIT/HAL_NOT_SUPPORTED；上下文：主循环。
 */
int hal_i2c_init(hal_i2c_t *handle, const hal_i2c_config_t *config)
{
    uint32_t scl = 100000UL;
    uint32_t twbr;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->address_mode == HAL_I2C_ADDR_10BIT) {
        return HAL_NOT_SUPPORTED;
    }
    if (config->id != 0U) {
        return HAL_NOT_SUPPORTED;   /* AVR 仅有一路 I2C */
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (config->speed == HAL_I2C_SPEED_FAST) {
        scl = 400000UL;
    }
    twbr = ((uint32_t)F_CPU / scl);
    twbr = (twbr > 16UL) ? ((twbr - 16UL) / 2UL) : 0UL;
    if (twbr < 10UL) {
        twbr = 10UL;
    }
    if (twbr > 255UL) {
        twbr = 255UL;
    }
    TWSR = 0U;                                  /* 预分频 1 */
    TWBR = (uint8_t)twbr;
    TWCR = (uint8_t)(1U << TWEN);

    handle->config = *config;
    handle->tx_dma = NULL;
    handle->rx_dma = NULL;
    handle->callback = NULL;
    handle->user_data = NULL;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_i2c_deinit：写 TWCR=0 关闭 TWI，并复位句柄；上下文：主循环。
 */
int hal_i2c_deinit(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    TWCR = 0U;
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_i2c_master_transmit：主机发送。流程 START（状态 0x08/0x10）→
 * SLA+W（期望 0x18）→ 逐字节写（期望 0x28）→ STOP。
 * 任一步失败均先发 STOP 释放总线再返回错误；上下文：主循环，阻塞式。
 */
int hal_i2c_master_transmit(hal_i2c_t *handle, uint16_t address,
                                       const uint8_t *data, size_t length,
                                       uint32_t timeout)
{
    uint8_t status = 0U;
    int result;
    size_t i;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_INVALID_PARAM;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || (status != 0x08U && status != 0x10U)) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)(address << 1), 0x18U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    for (i = 0U; i < length; i++) {
        result = avr_i2c_write(data[i], 0x28U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    avr_i2c_stop();
    return HAL_OK;
}

/*
 * hal_i2c_master_receive：主机接收。START → SLA+R（期望 0x40）→
 * 逐字节读，最后一字节回 NACK（状态 0x58），其余 ACK（0x50）→ STOP。
 * 失败路径发 STOP 并返回错误；上下文：主循环，阻塞式。
 */
int hal_i2c_master_receive(hal_i2c_t *handle, uint16_t address,
                                      uint8_t *data, size_t length, uint32_t timeout)
{
    uint8_t status = 0U;
    int result;
    size_t i;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_INVALID_PARAM;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || (status != 0x08U && status != 0x10U)) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)((address << 1) | 1U), 0x40U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    for (i = 0U; i < length; i++) {
        result = avr_i2c_read(&data[i], (i + 1U) < length, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    avr_i2c_stop();
    return HAL_OK;
}

/*
 * hal_i2c_master_transfer：先写后读的复合传输。
 * 写阶段成功后再发重复 START（期望状态 0x10）并切到 SLA+R 读 rx_length 字节。
 * 任一阶段失败均发 STOP 返回错误；上下文：主循环，阻塞式。
 */
int hal_i2c_master_transfer(hal_i2c_t *handle, uint16_t address,
                                       const uint8_t *tx_data, size_t tx_length,
                                       uint8_t *rx_data, size_t rx_length,
                                       uint32_t timeout)
{
    uint8_t status = 0U;
    int result;
    size_t i;

    if (handle == NULL || (tx_data == NULL && rx_data == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (tx_length == 0U && rx_length == 0U) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || (status != 0x08U && status != 0x10U)) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)(address << 1), 0x18U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    for (i = 0U; i < tx_length; i++) {
        result = avr_i2c_write(tx_data[i], 0x28U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    if (rx_length > 0U) {
        result = avr_i2c_start(timeout, &status);
        if (result != HAL_OK || status != 0x10U) {
            avr_i2c_stop();
            return (result != HAL_OK) ? result : HAL_ERROR;
        }
        result = avr_i2c_write((uint8_t)((address << 1) | 1U), 0x40U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
        for (i = 0U; i < rx_length; i++) {
            result = avr_i2c_read(&rx_data[i], (i + 1U) < rx_length, timeout);
            if (result != HAL_OK) {
                avr_i2c_stop();
                return result;
            }
        }
    }
    avr_i2c_stop();
    return HAL_OK;
}

/*
 * hal_i2c_mem_write：写设备寄存器。reg_size 仅支持 8/16 位，16 位时先发高字节。
 * 流程 START → SLA+W → 寄存器地址 → 数据 → STOP；失败路径发 STOP。
 * 返回 HAL_OK/错误码；上下文：主循环。
 */
int hal_i2c_mem_write(hal_i2c_t *handle, uint16_t address,
                                 uint16_t reg, uint8_t reg_size,
                                 const uint8_t *data, size_t length, uint32_t timeout)
{
    uint8_t status = 0U;
    int result;
    size_t i;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (length == 0U || (reg_size != 8U && reg_size != 16U)) {
        return HAL_INVALID_PARAM;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || (status != 0x08U && status != 0x10U)) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)(address << 1), 0x18U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    if (reg_size == 16U) {
        result = avr_i2c_write((uint8_t)(reg >> 8), 0x28U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    result = avr_i2c_write((uint8_t)(reg & 0xFFU), 0x28U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    for (i = 0U; i < length; i++) {
        result = avr_i2c_write(data[i], 0x28U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    avr_i2c_stop();
    return HAL_OK;
}

/*
 * hal_i2c_mem_read：读设备寄存器。先以 SLA+W 写寄存器地址，再重复 START
 * 切换 SLA+R 读取 length 字节（最后一字节 NACK）；失败路径发 STOP。
 * 返回 HAL_OK/错误码；上下文：主循环。
 */
int hal_i2c_mem_read(hal_i2c_t *handle, uint16_t address,
                                uint16_t reg, uint8_t reg_size,
                                uint8_t *data, size_t length, uint32_t timeout)
{
    uint8_t status = 0U;
    int result;
    size_t i;

    if (handle == NULL || data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (length == 0U || (reg_size != 8U && reg_size != 16U)) {
        return HAL_INVALID_PARAM;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || (status != 0x08U && status != 0x10U)) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)(address << 1), 0x18U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    if (reg_size == 16U) {
        result = avr_i2c_write((uint8_t)(reg >> 8), 0x28U, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    result = avr_i2c_write((uint8_t)(reg & 0xFFU), 0x28U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    result = avr_i2c_start(timeout, &status);
    if (result != HAL_OK || status != 0x10U) {
        avr_i2c_stop();
        return (result != HAL_OK) ? result : HAL_ERROR;
    }
    result = avr_i2c_write((uint8_t)((address << 1) | 1U), 0x40U, timeout);
    if (result != HAL_OK) {
        avr_i2c_stop();
        return result;
    }
    for (i = 0U; i < length; i++) {
        result = avr_i2c_read(&data[i], (i + 1U) < length, timeout);
        if (result != HAL_OK) {
            avr_i2c_stop();
            return result;
        }
    }
    avr_i2c_stop();
    return HAL_OK;
}

/*
 * hal_i2c_master_transmit_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_i2c_master_transmit_dma(hal_i2c_t *handle, uint16_t address,
                                           const uint8_t *data, size_t length)
{
    HAL_UNUSED(address);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2c_master_receive_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_i2c_master_receive_dma(hal_i2c_t *handle, uint16_t address,
                                          uint8_t *data, size_t length)
{
    HAL_UNUSED(address);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2c_is_device_ready：探测地址是否存在。最多 trials 次（0 视为 1）尝试
 * START + SLA+W，收到 ACK 即返回 HAL_OK，全部失败返回 HAL_ERROR。
 * 每次探测后发 STOP；上下文：主循环。
 */
int hal_i2c_is_device_ready(hal_i2c_t *handle, uint16_t address,
                                       uint32_t trials, uint32_t timeout)
{
    uint32_t attempt;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (trials == 0U) {
        trials = 1U;
    }
    for (attempt = 0U; attempt < trials; attempt++) {
        uint8_t status = 0U;
        int result = avr_i2c_start(timeout, &status);

        if (result == HAL_OK && (status == 0x08U || status == 0x10U)) {
            result = avr_i2c_write((uint8_t)(address << 1), 0x18U, timeout);
        } else if (result == HAL_OK) {
            result = HAL_ERROR;
        }
        avr_i2c_stop();
        if (result == HAL_OK) {
            return HAL_OK;
        }
    }
    return HAL_ERROR;
}

/*
 * hal_i2c_bus_recover：软件恢复总线。发送 STOP 释放，再写 TWCR 仅置 TWEN
 * 复位 TWI 状态机；返回 HAL_OK；上下文：主循环。
 */
int hal_i2c_bus_recover(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    avr_i2c_stop();
    TWCR = (uint8_t)(1U << TWEN);
    return HAL_OK;
}

/*
 * hal_i2c_abort：中止当前传输，委托 hal_i2c_bus_recover 恢复总线。
 */
int hal_i2c_abort(hal_i2c_t *handle)
{
    return hal_i2c_bus_recover(handle);
}

/*
 * hal_i2c_get_state：返回句柄状态；NULL 返回 HAL_STATE_RESET。
 */
hal_state_e hal_i2c_get_state(hal_i2c_t *handle)
{
    return (handle != NULL) ? handle->base.state : HAL_STATE_RESET;
}

/* ---------------- TIM ---------------- */
/*
 * avr_tim_cs_bits：预分频值映射到 TCCRnB 的 CS 位值（1/8/64/256/1024 → 1..5）；
 * 非标准值默认按 clk/64（3）。
 */
static uint8_t avr_tim_cs_bits(uint32_t prescaler)
{
    switch (prescaler) {
    case 1U:    return 1U;
    case 8U:    return 2U;
    case 64U:   return 3U;
    case 256U:  return 4U;
    case 1024U: return 5U;
    default:    return 3U;
    }
}

/*
 * avr_tim_alloc：分配定时器，优先顺序 1、2、0（尽量避开 Timer0 毫秒时基）。
 * 返回空闲索引 0..2，全部占用返回 0xFF。
 */
static uint8_t avr_tim_alloc(void)
{
    static const uint8_t order[3] = { 1U, 2U, 0U };
    uint8_t i;

    for (i = 0U; i < 3U; i++) {
        if (s_tim_owner[order[i]] == NULL) {
            return order[i];
        }
    }
    return 0xFFU;
}

/*
 * avr_tim_index：由句柄反查其在 s_tim_owner 中的索引；未登记返回 0xFF。
 */
static uint8_t avr_tim_index(const hal_tim_t *handle)
{
    uint8_t i;

    for (i = 0U; i < 3U; i++) {
        if (s_tim_owner[i] == handle) {
            return i;
        }
    }
    return 0xFFU;
}

/*
 * avr_tim_set_period_reg：写比较寄存器 OCRnA 作为 CTC 周期。
 * Timer0/2 为 8 位（>255 饱和），Timer1 为 16 位（>65535 饱和）；无返回值。
 */
static void avr_tim_set_period_reg(uint8_t index, uint32_t period)
{
    switch (index) {
    case 0U: OCR0A = (uint8_t)((period > 255U) ? 255U : period); break;
    case 1U:
        OCR1A = (uint16_t)((period > 65535U) ? 65535U : period);
        break;
    case 2U: OCR2A = (uint8_t)((period > 255U) ? 255U : period); break;
    default: break;
    }
}

/*
 * hal_tim_init：初始化一个通用定时器为 CTC 模式。
 * 分配索引后清 TCCRnA，TCCRnB 置 WGM02/WGM12/WGM22 选 CTC（TOP=OCRnA），
 * 写周期寄存器，计数器清零并关闭比较中断；初始化时保持停止（CS=0），
 * 由 hal_tim_start() 启动。返回 HAL_OK/HAL_NO_MEMORY/HAL_ALREADY_INIT。
 */
int hal_tim_init(hal_tim_t *handle, const hal_tim_config_t *config)
{
    uint8_t index;
    uint8_t cs;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    index = avr_tim_alloc();
    if (index == 0xFFU) {
        return HAL_NO_MEMORY;
    }
    cs = avr_tim_cs_bits(config->prescaler);
    switch (index) {
    case 0U:
        TCCR0A = 0U;
        TCCR0B = (uint8_t)(1U << WGM02);
        break;
    case 1U:
        TCCR1A = 0U;
        TCCR1B = (uint8_t)(1U << WGM12);
        break;
    default:
        TCCR2A = 0U;
        TCCR2B = (uint8_t)(1U << WGM22);
        break;
    }
    avr_tim_set_period_reg(index, config->period);
    HAL_UNUSED(cs);        /* 初始化时保持停止，start() 再设置 CS */
    switch (index) {
    case 0U: TCNT0 = 0U; TIMSK0 &= (uint8_t)~(1U << OCIE0A); break;
    case 1U: TCNT1 = 0U; TIMSK1 &= (uint8_t)~(1U << OCIE1A); break;
    default: TCNT2 = 0U; TIMSK2 &= (uint8_t)~(1U << OCIE2A); break;
    }
    s_tim_owner[index] = handle;
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    (void)avr_base_init(&handle->base, NULL);
    return HAL_OK;
}

/*
 * hal_tim_deinit：停止定时器、释放占用表并复位句柄；上下文：主循环。
 */
int hal_tim_deinit(hal_tim_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    if (index < 3U) {
        (void)hal_tim_stop(handle);
        s_tim_owner[index] = NULL;
    }
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_tim_start：写 TCCRnB 低 3 位 CS 启动时钟（保留高位模式位）；返回 HAL_OK。
 */
int hal_tim_start(hal_tim_t *handle)
{
    uint8_t index;
    uint8_t cs;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    cs = avr_tim_cs_bits(handle->config.prescaler);
    switch (index) {
    case 0U: TCCR0B = (uint8_t)((TCCR0B & 0xF8U) | cs); break;
    case 1U: TCCR1B = (uint8_t)((TCCR1B & 0xF8U) | cs); break;
    default: TCCR2B = (uint8_t)((TCCR2B & 0xF8U) | cs); break;
    }
    return HAL_OK;
}

/*
 * hal_tim_stop：清 TCCRnB 低 3 位停止时钟；未登记返回 HAL_NOT_READY。
 */
int hal_tim_stop(hal_tim_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    switch (index) {
    case 0U: TCCR0B &= (uint8_t)0xF8U; break;
    case 1U: TCCR1B &= (uint8_t)0xF8U; break;
    case 2U: TCCR2B &= (uint8_t)0xF8U; break;
    default: return HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * hal_tim_start_it：置 OCIEnA 使能比较中断后再启动定时器。
 * 返回 HAL_OK 或 HAL_NOT_READY；上下文：主循环。
 */
int hal_tim_start_it(hal_tim_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    switch (index) {
    case 0U: TIMSK0 |= (uint8_t)(1U << OCIE0A); break;
    case 1U: TIMSK1 |= (uint8_t)(1U << OCIE1A); break;
    case 2U: TIMSK2 |= (uint8_t)(1U << OCIE2A); break;
    default: return HAL_NOT_READY;
    }
    return hal_tim_start(handle);
}

/*
 * hal_tim_stop_it：清 OCIEnA 关闭比较中断并停止定时器；上下文：主循环。
 */
int hal_tim_stop_it(hal_tim_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    switch (index) {
    case 0U: TIMSK0 &= (uint8_t)~(1U << OCIE0A); break;
    case 1U: TIMSK1 &= (uint8_t)~(1U << OCIE1A); break;
    case 2U: TIMSK2 &= (uint8_t)~(1U << OCIE2A); break;
    default: return HAL_NOT_READY;
    }
    return hal_tim_stop(handle);
}

/*
 * hal_tim_set_period：更新 OCRnA 与句柄配置；未登记返回 HAL_NOT_READY。
 */
int hal_tim_set_period(hal_tim_t *handle, uint32_t period)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    avr_tim_set_period_reg(index, period);
    handle->config.period = period;
    return HAL_OK;
}

/*
 * hal_tim_set_prescaler：重设 TCCRnB 的 CS 位并更新配置；未登记返回 HAL_NOT_READY。
 */
int hal_tim_set_prescaler(hal_tim_t *handle, uint32_t prescaler)
{
    uint8_t index;
    uint8_t cs;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    cs = avr_tim_cs_bits(prescaler);
    switch (index) {
    case 0U: TCCR0B = (uint8_t)((TCCR0B & 0xF8U) | cs); break;
    case 1U: TCCR1B = (uint8_t)((TCCR1B & 0xF8U) | cs); break;
    default: TCCR2B = (uint8_t)((TCCR2B & 0xF8U) | cs); break;
    }
    handle->config.prescaler = prescaler;
    return HAL_OK;
}

/*
 * hal_tim_set_counter：直接写 TCNTn 计数器初值；未登记返回 HAL_NOT_READY。
 */
int hal_tim_set_counter(hal_tim_t *handle, uint32_t counter)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_tim_index(handle);
    switch (index) {
    case 0U: TCNT0 = (uint8_t)counter; break;
    case 1U: TCNT1 = (uint16_t)counter; break;
    case 2U: TCNT2 = (uint8_t)counter; break;
    default: return HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * hal_tim_get_counter：读 TCNTn 当前计数值；未初始化或未登记返回 0。
 */
uint32_t hal_tim_get_counter(hal_tim_t *handle)
{
    uint8_t index;

    if (handle == NULL || handle->base.state == HAL_STATE_RESET) {
        return 0U;
    }
    index = avr_tim_index(handle);
    switch (index) {
    case 0U: return (uint32_t)TCNT0;
    case 1U: return (uint32_t)TCNT1;
    case 2U: return (uint32_t)TCNT2;
    default: return 0U;
    }
}

/*
 * avr_tim_irq：比较匹配中断的公共处理，从占用表取句柄并回调 HAL_EVENT_COMPLETE。
 * 上下文：中断；回调须短小，不可调用阻塞 API；无返回值。
 */
static void avr_tim_irq(uint8_t index)
{
    hal_tim_t *handle = s_tim_owner[index];

    if (handle != NULL && handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
}

/*
 * ISR(TIMER0_COMPA_vect)：Timer0 比较匹配 A 中断，调用 avr_tim_irq(0) 分发回调。
 * 触发条件：TCNT0 与 OCR0A 相等且 TIMSK0 的 OCIE0A 使能。
 * 上下文：中断；s_tim_owner 在 init/deinit 中由主循环写，运行期只读。
 */
ISR(TIMER0_COMPA_vect)
{
    avr_tim_irq(0U);
}

/*
 * ISR(TIMER1_COMPA_vect)：Timer1 比较匹配 A 中断，调用 avr_tim_irq(1) 分发回调。
 * 触发条件：TCNT1 与 OCR1A 相等且 TIMSK1 的 OCIE1A 使能。
 * 上下文：中断；回调须短小。
 */
ISR(TIMER1_COMPA_vect)
{
    avr_tim_irq(1U);
}

/*
 * ISR(TIMER2_COMPA_vect)：Timer2 比较匹配 A 中断，调用 avr_tim_irq(2) 分发回调。
 * 触发条件：TCNT2 与 OCR2A 相等且 TIMSK2 的 OCIE2A 使能。
 * 上下文：中断；回调须短小。
 */
ISR(TIMER2_COMPA_vect)
{
    avr_tim_irq(2U);
}

/* ---------------- PWM ---------------- */
/*
 * avr_pwm_alloc：分配 PWM 定时器，优先顺序 1、2、0（Timer0 与毫秒时基共用，最后用）。
 * 返回空闲索引 0..2，全占用返回 0xFF。
 */
static uint8_t avr_pwm_alloc(void)
{
    static const uint8_t order[3] = { 1U, 2U, 0U };
    uint8_t i;

    for (i = 0U; i < 3U; i++) {
        if (s_pwm_owner[order[i]] == NULL) {
            return order[i];
        }
    }
    return 0xFFU;
}

/*
 * avr_pwm_index：由句柄反查其在 s_pwm_owner 中的索引；未登记返回 0xFF。
 */
static uint8_t avr_pwm_index(const hal_pwm_t *handle)
{
    uint8_t i;

    for (i = 0U; i < 3U; i++) {
        if (s_pwm_owner[i] == handle) {
            return i;
        }
    }
    return 0xFFU;
}

/*
 * avr_pwm_output_pin：把 PWM 通道对应引脚置为输出（置 DDRx 位）。
 * Timer0：通道1=PD6(OC0A)、通道2=PD5(OC0B)；Timer1：PB1(OC1A)/PB2(OC1B)；
 * Timer2：PB3(OC2A)/PD3(OC2B)；无返回值。
 */
static void avr_pwm_output_pin(uint8_t index, uint8_t channel)
{
    switch (index) {
    case 0U:
        if (channel == 1U) { DDRD |= (uint8_t)(1U << PD6); }
        else { DDRD |= (uint8_t)(1U << PD5); }
        break;
    case 1U:
        if (channel == 1U) { DDRB |= (uint8_t)(1U << PB1); }
        else { DDRB |= (uint8_t)(1U << PB2); }
        break;
    default:
        if (channel == 1U) { DDRB |= (uint8_t)(1U << PB3); }
        else { DDRD |= (uint8_t)(1U << PD3); }
        break;
    }
}

/*
 * avr_pwm_com_bits：生成比较输出模式位。通道1 取 COM1A1、通道2 取 COM1B1
 * （三个定时器中同名位位置一致），高极性仅置高位；低极性同时置相邻低位，
 * 形成反相输出。返回写入 TCCRnA 的高 2 位掩码。
 */
static uint8_t avr_pwm_com_bits(uint8_t channel, hal_pwm_polarity_e polarity)
{
    uint8_t high_bit = (channel == 1U) ? (uint8_t)COM1A1 : (uint8_t)COM1B1;
    uint8_t bits = (uint8_t)(1U << high_bit);

    if (polarity == HAL_PWM_POLARITY_LOW) {
        bits |= (uint8_t)(1U << (high_bit - 1U));
    }
    return bits;
}

/*
 * avr_pwm_clock_bits：按频率与 8 位分辨率（256 级）反推预分频。
 * 需求分频 = F_CPU/(freq*256)，在 {1,8,64,256,1024} 中取首个满足项，
 * 返回对应 CS 位值（1..5）；freq=0 返回 3（clk/64），超范围返回 5（clk/1024）。
 */
static uint8_t avr_pwm_clock_bits(uint32_t frequency)
{
    static const uint16_t divisors[5] = { 1U, 8U, 64U, 256U, 1024U };
    uint32_t required;
    uint8_t i;

    if (frequency == 0U) {
        return 3U;
    }
    required = (uint32_t)F_CPU / (frequency * 256UL);
    if (required == 0U) {
        required = 1U;
    }
    for (i = 0U; i < 5U; i++) {
        if (divisors[i] >= required) {
            return (uint8_t)(i + 1U);
        }
    }
    return 5U;
}

/*
 * avr_pwm_write_duty：写占空比。duty 为万分比（0..10000），
 * 比较值 = duty*255/10000，写入对应 OCRnx（Timer1 用 16 位寄存器存 8 位值）；
 * 无返回值，写入后立即生效。
 */
static void avr_pwm_write_duty(uint8_t index, uint8_t channel, uint32_t duty)
{
    uint8_t compare = (uint8_t)((duty * 255UL) / 10000UL);

    switch (index) {
    case 0U:
        if (channel == 1U) { OCR0A = compare; } else { OCR0B = compare; }
        break;
    case 1U:
        if (channel == 1U) {
            OCR1A = (uint16_t)((duty * 255UL) / 10000UL);
        } else {
            OCR1B = (uint16_t)((duty * 255UL) / 10000UL);
        }
        break;
    default:
        if (channel == 1U) { OCR2A = compare; } else { OCR2B = compare; }
        break;
    }
}

/*
 * hal_pwm_init：初始化 PWM 通道，定时器索引由平台自动分配。
 * Timer0/2：TCCRnA 置 WGMn1|WGMn0（快速 PWM，TOP=0xFF），TCCRnB 写 CS 预分频；
 * Timer1：ICR1=255 作为 TOP（模式 14），TCCR1A 置 WGM11 与 COM 位，
 * TCCR1B 置 WGM13|WGM12|CS。随后置输出引脚方向、写初始占空比并登记占用表。
 * 返回 HAL_OK/HAL_NO_MEMORY/HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_pwm_init(hal_pwm_t *handle, const hal_pwm_config_t *config)
{
    uint8_t index;
    uint8_t cs;
    uint8_t com;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->frequency == 0U || config->duty > 10000U) {
        return HAL_INVALID_PARAM;
    }
    if (config->id != 0U) {
        return HAL_NOT_SUPPORTED;   /* 编号由平台自动分配 */
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    handle->config = *config;
    if (handle->config.channel < 1U || handle->config.channel > 2U) {
        handle->config.channel = 1U;
    }
    index = avr_pwm_alloc();
    if (index == 0xFFU) {
        return HAL_NO_MEMORY;
    }
    cs = avr_pwm_clock_bits(config->frequency);
    com = avr_pwm_com_bits(handle->config.channel, config->polarity);
    switch (index) {
    case 0U:
        TCCR0A = (uint8_t)((1U << WGM01) | (1U << WGM00) | com);
        TCCR0B = cs;
        break;
    case 1U:
        ICR1 = 255U;
        TCCR1A = (uint8_t)((1U << WGM11) | com);
        TCCR1B = (uint8_t)((1U << WGM13) | (1U << WGM12) | cs);
        break;
    default:
        TCCR2A = (uint8_t)((1U << WGM21) | (1U << WGM20) | com);
        TCCR2B = cs;
        break;
    }
    avr_pwm_output_pin(index, handle->config.channel);
    avr_pwm_write_duty(index, handle->config.channel, config->duty);
    s_pwm_owner[index] = handle;
    (void)avr_base_init(&handle->base, NULL);
    return HAL_OK;
}

/*
 * hal_pwm_deinit：停止 PWM、清 TCCRnA（断开输出）、释放占用表并复位句柄。
 */
int hal_pwm_deinit(hal_pwm_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_pwm_index(handle);
    if (index < 3U) {
        (void)hal_pwm_stop(handle);
        switch (index) {
        case 0U: TCCR0A = 0U; break;
        case 1U: TCCR1A = 0U; break;
        default: TCCR2A = 0U; break;
        }
        s_pwm_owner[index] = NULL;
    }
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_pwm_start：写 TCCRnB 的 CS 预分频启动 PWM 输出；返回 HAL_OK。
 */
int hal_pwm_start(hal_pwm_t *handle)
{
    uint8_t index;
    uint8_t cs;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_pwm_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    cs = avr_pwm_clock_bits(handle->config.frequency);
    switch (index) {
    case 0U: TCCR0B = (uint8_t)((TCCR0B & 0xF8U) | cs); break;
    case 1U: TCCR1B = (uint8_t)((TCCR1B & 0xF8U) | cs); break;
    default: TCCR2B = (uint8_t)((TCCR2B & 0xF8U) | cs); break;
    }
    return HAL_OK;
}

/*
 * hal_pwm_stop：清 TCCRnB 低 3 位停止 PWM 时钟；未登记返回 HAL_NOT_READY。
 */
int hal_pwm_stop(hal_pwm_t *handle)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_pwm_index(handle);
    switch (index) {
    case 0U: TCCR0B &= (uint8_t)0xF8U; break;
    case 1U: TCCR1B &= (uint8_t)0xF8U; break;
    case 2U: TCCR2B &= (uint8_t)0xF8U; break;
    default: return HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * hal_pwm_set_frequency：重算 CS 预分频并更新配置；frequency=0 返回 HAL_INVALID_PARAM。
 */
int hal_pwm_set_frequency(hal_pwm_t *handle, uint32_t frequency)
{
    uint8_t index;
    uint8_t cs;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (frequency == 0U) {
        return HAL_INVALID_PARAM;
    }
    index = avr_pwm_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    cs = avr_pwm_clock_bits(frequency);
    switch (index) {
    case 0U: TCCR0B = (uint8_t)((TCCR0B & 0xF8U) | cs); break;
    case 1U: TCCR1B = (uint8_t)((TCCR1B & 0xF8U) | cs); break;
    default: TCCR2B = (uint8_t)((TCCR2B & 0xF8U) | cs); break;
    }
    handle->config.frequency = frequency;
    return HAL_OK;
}

/*
 * hal_pwm_set_duty：更新 OCRnx 比较值；duty>10000 返回 HAL_INVALID_PARAM。
 */
int hal_pwm_set_duty(hal_pwm_t *handle, uint32_t duty)
{
    uint8_t index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (duty > 10000U) {
        return HAL_INVALID_PARAM;
    }
    index = avr_pwm_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    avr_pwm_write_duty(index, handle->config.channel, duty);
    handle->config.duty = duty;
    return HAL_OK;
}

/*
 * hal_pwm_set_polarity：重写 TCCRnA 高 2 位比较输出模式（保留低 4 位波形位），
 * 并更新配置；未登记返回 HAL_NOT_READY。
 */
int hal_pwm_set_polarity(hal_pwm_t *handle,
                                    hal_pwm_polarity_e polarity)
{
    uint8_t index;
    uint8_t com;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    index = avr_pwm_index(handle);
    if (index >= 3U) {
        return HAL_NOT_READY;
    }
    com = avr_pwm_com_bits(handle->config.channel, polarity);
    switch (index) {
    case 0U: TCCR0A = (uint8_t)((TCCR0A & 0x0FU) | com); break;
    case 1U: TCCR1A = (uint8_t)((TCCR1A & 0x0FU) | com); break;
    default: TCCR2A = (uint8_t)((TCCR2A & 0x0FU) | com); break;
    }
    handle->config.polarity = polarity;
    return HAL_OK;
}

/* ---------------- CAPTURE（Timer1 ICP1 = PB0） ---------------- */
/*
 * hal_capture_init：初始化 Timer1 输入捕获（ICP1=PB0）。
 * 寄存器：TCCR1A=0；TCCR1B 写 CS 预分频；上升沿或双边沿置 ICES1，
 * filter 非 0 置 ICNC1（4 次采样噪声抑制）；TCNT1 清零；读 ICR1 清捕获标志；
 * 清 TIMSK1 的 ICIE1（由 start 再使能）。已被占用返回 HAL_NO_MEMORY。
 */
int hal_capture_init(hal_capture_t *handle,
                                const hal_capture_config_t *config)
{
    uint8_t cs;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    if (s_capture_owner != NULL) {
        return HAL_NO_MEMORY;
    }
    cs = avr_tim_cs_bits(config->prescaler);
    TCCR1A = 0U;
    TCCR1B = cs;
    if (config->edge == HAL_CAPTURE_RISING || config->edge == HAL_CAPTURE_BOTH) {
        TCCR1B |= (uint8_t)(1U << ICES1);
    }
    if (config->filter != 0U) {
        TCCR1B |= (uint8_t)(1U << ICNC1);
    }
    TCNT1 = 0U;
    s_capture_value = ICR1;
    TIMSK1 &= (uint8_t)~(1U << ICIE1);
    s_capture_owner = handle;
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_capture_start：置 TIMSK1 的 ICIE1 使能捕获中断；返回 HAL_OK。
 */
int hal_capture_start(hal_capture_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    TIMSK1 |= (uint8_t)(1U << ICIE1);
    return HAL_OK;
}

/*
 * hal_capture_stop：清 TIMSK1 的 ICIE1 关闭捕获中断；返回 HAL_OK。
 */
int hal_capture_stop(hal_capture_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    TIMSK1 &= (uint8_t)~(1U << ICIE1);
    return HAL_OK;
}

/*
 * hal_capture_start_it：捕获本身即中断方式，等价于 hal_capture_start。
 */
int hal_capture_start_it(hal_capture_t *handle)
{
    return hal_capture_start(handle);
}

/*
 * hal_capture_get_value：返回 ISR 保存的最近一次捕获值 s_capture_value（volatile）。
 * 未初始化返回 0；上下文：主循环。
 */
uint32_t hal_capture_get_value(hal_capture_t *handle)
{
    if (handle == NULL || handle->base.state == HAL_STATE_RESET) {
        return 0U;
    }
    return (uint32_t)s_capture_value;
}

/*
 * ISR(TIMER1_CAPT_vect)：Timer1 输入捕获中断。
 * 触发：ICP1 引脚检测到 ICES1 指定边沿。读 ICR1 存入 volatile 的 s_capture_value
 * （主循环经 hal_capture_get_value 读取）；双边沿模式翻转 ICES1 以捕获下一沿；
 * 有回调时回调 HAL_EVENT_COMPLETE。上下文：中断，回调须短小。
 */
ISR(TIMER1_CAPT_vect)
{
    s_capture_value = ICR1;
    if (s_capture_owner != NULL) {
        if (s_capture_owner->config.edge == HAL_CAPTURE_BOTH) {
            TCCR1B ^= (uint8_t)(1U << ICES1);
        }
        if (s_capture_owner->callback != NULL) {
            s_capture_owner->callback(s_capture_owner, HAL_EVENT_COMPLETE,
                                      s_capture_owner->user_data);
        }
    }
}

/* ---------------- ENCODER ---------------- */
/*
 * hal_encoder_init：AVR 平台未实现编码器接口，config 未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_encoder_init(hal_encoder_t *handle,
                                const hal_encoder_config_t *config)
{
    HAL_UNUSED(config);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_encoder_start：未实现编码器接口，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_encoder_start(hal_encoder_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_encoder_stop：未实现编码器接口，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_encoder_stop(hal_encoder_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_encoder_get_count：未实现编码器接口，恒返回 0。
 */
int32_t hal_encoder_get_count(hal_encoder_t *handle)
{
    HAL_UNUSED(handle);
    return 0;
}

/*
 * hal_encoder_set_count：未实现编码器接口，参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_encoder_set_count(hal_encoder_t *handle, int32_t count)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(count);
    return HAL_NOT_SUPPORTED;
}

/* ---------------- WDG ---------------- */
static uint8_t s_wdg_bits = 0U;

/*
 * avr_wdg_encode：把档位索引编码为 WDTCSR 的 WDP 位。
 * 低 3 位对应 WDP2..0，索引 bit3 映射到 WDP3（第 5 位）；返回待写入的位组合。
 */
static uint8_t avr_wdg_encode(uint8_t index)
{
    return (uint8_t)((index & 0x07U) | ((index & 0x08U) ? (1U << WDP3) : 0U));
}

/*
 * avr_wdg_bits_for：在 16 ms..8 s 的 10 档超时表中选首个 >= timeout_ms 的档位，
 * 超出表范围取最大档（8 s）。返回 avr_wdg_encode() 编码后的 WDP 位。
 */
static uint8_t avr_wdg_bits_for(uint32_t timeout_ms)
{
    static const uint32_t timeouts[10] = {
        16UL, 32UL, 64UL, 125UL, 250UL, 500UL, 1000UL, 2000UL, 4000UL, 8000UL
    };
    uint8_t i;

    for (i = 0U; i < 10U; i++) {
        if (timeouts[i] >= timeout_ms) {
            return avr_wdg_encode(i);
        }
    }
    return avr_wdg_encode(9U);
}

/*
 * hal_wdg_init：初始化看门狗（不支持窗口模式）。
 * 计算 WDP 位写入 WDTCSR（不含 WDE，此时不启动），保存配置并置句柄就绪。
 * 返回 HAL_OK/HAL_ALREADY_INIT/HAL_NOT_SUPPORTED；上下文：主循环。
 */
int hal_wdg_init(hal_wdg_t *handle, const hal_wdg_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->type == HAL_WDG_WINDOW) {
        return HAL_NOT_SUPPORTED;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    s_wdg_bits = avr_wdg_bits_for(config->timeout_ms);
    WDTCSR = s_wdg_bits;
    handle->config = *config;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_wdg_start：启动看门狗。先写 WDCE|WDE 解锁（须在 4 个时钟周期内完成后续写），
 * 再写 WDE|WDP 位使能；返回 HAL_OK；上下文：主循环。
 */
int hal_wdg_start(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    WDTCSR = (uint8_t)((1U << WDCE) | (1U << WDE));
    WDTCSR = (uint8_t)((1U << WDE) | s_wdg_bits);
    return HAL_OK;
}

/*
 * hal_wdg_refresh：喂狗，调用 wdt_reset() 重装计数器；返回 HAL_OK。
 */
int hal_wdg_refresh(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    wdt_reset();
    return HAL_OK;
}

/*
 * hal_wdg_stop：关闭看门狗。同样先写 WDCE|WDE 解锁，再写 0 清除 WDE；上下文：主循环。
 */
int hal_wdg_stop(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    WDTCSR = (uint8_t)((1U << WDCE) | (1U << WDE));
    WDTCSR = 0U;
    return HAL_OK;
}

/*
 * hal_wdg_is_reset：查询本次复位是否由看门狗引起（MCUSR 的 WDRF 位）；只读。
 */
bool hal_wdg_is_reset(void)
{
    return (MCUSR & (uint8_t)(1U << WDRF)) != 0U;
}

/*
 * hal_wdg_clear_reset_flag：清除 MCUSR 的 WDRF 复位标志；无返回值。
 */
void hal_wdg_clear_reset_flag(void)
{
    MCUSR &= (uint8_t)~(1U << WDRF);
}

/* ---------------- RTC（软件时间） ---------------- */
/*
 * avr_epoch_days：公历日期转 1970-01-01 起的天数（Howard Hinnant 算法）。
 * 参数 year/month/day；返回天数的 32 位值，调用方均使用 2000 年后的日期。
 * 纯计算，无寄存器访问；上下文：主循环。
 */
static uint32_t avr_epoch_days(uint16_t year, uint8_t month, uint8_t day)
{
    int y = (int)year;
    int m = (int)month;
    int era;
    unsigned yoe;
    unsigned doy;
    unsigned doe;
    int d;

    y -= (m <= 2) ? 1 : 0;
    era = (y >= 0 ? y : (y - 399)) / 400;
    yoe = (unsigned)(y - era * 400);
    d = m + ((m > 2) ? -3 : 9);
    doy = (unsigned)((153 * d + 2) / 5) + (unsigned)day - 1U;
    doe = yoe * 365U + yoe / 4U - yoe / 100U + doy;
    return (uint32_t)((long)era * 146097L + (long)doe - 719468L);
}

/*
 * avr_civil_from_days：天数（1970-01-01 起）反算公历年月日。
 * days：输入天数；year/month/day：输出指针；纯计算，无寄存器访问。
 */
static void avr_civil_from_days(uint32_t days, uint16_t *year, uint8_t *month,
                                uint8_t *day)
{
    int32_t z = (int32_t)days + 719468;
    int32_t era = (z >= 0 ? z : (z - 146096)) / 146097;
    uint32_t doe = (uint32_t)(z - era * 146097);
    uint32_t yoe = (doe - doe / 1460U + doe / 36524U - doe / 146096U) / 365U;
    int32_t y = (int32_t)yoe + era * 400;
    uint32_t doy = doe - (365U * yoe + yoe / 4U - yoe / 100U);
    uint32_t mp = (5U * doy + 2U) / 153U;
    uint32_t d = doy - (153U * mp + 2U) / 5U + 1U;
    uint32_t m = mp + ((mp < 10U) ? 3U : (uint32_t)-9);

    y += (m <= 2U) ? 1 : 0;
    *year = (uint16_t)y;
    *month = (uint8_t)m;
    *day = (uint8_t)d;
}

/*
 * avr_rtc_apply_elapsed：以 s_rtc_base 为基准叠加经过秒数，展开年月日时分秒。
 * 星期按 (days+3)%7+1 计算，1=周一；elapsed_seconds 为自基准以来的秒数。
 */
static void avr_rtc_apply_elapsed(hal_rtc_time_t *time, uint32_t elapsed_seconds)
{
    uint32_t epoch = avr_epoch_days(s_rtc_base.year, s_rtc_base.month,
                                    s_rtc_base.day) * 86400UL;
    uint32_t total;
    uint32_t days;
    uint32_t seconds;

    epoch += (uint32_t)s_rtc_base.hour * 3600UL +
             (uint32_t)s_rtc_base.minute * 60UL + (uint32_t)s_rtc_base.second;
    total = epoch + elapsed_seconds;
    days = total / 86400UL;
    seconds = total % 86400UL;
    avr_civil_from_days(days, &time->year, &time->month, &time->day);
    time->hour = (uint8_t)(seconds / 3600UL);
    time->minute = (uint8_t)((seconds % 3600UL) / 60UL);
    time->second = (uint8_t)(seconds % 60UL);
    time->weekday = (uint8_t)(((days + 3UL) % 7UL) + 1UL);   /* 1=周一 */
}

/*
 * hal_rtc_init：初始化软件 RTC 基准为 2000-01-01 00:00:00，记录当前毫秒 tick
 * 并置有效标志。返回 HAL_OK，重复初始化返回 HAL_ALREADY_INIT；上下文：主循环。
 */
int hal_rtc_init(void)
{
    uint32_t days;

    if (s_rtc_valid) {
        return HAL_ALREADY_INIT;
    }
    s_rtc_base.year = 2000U;
    s_rtc_base.month = 1U;
    s_rtc_base.day = 1U;
    s_rtc_base.hour = 0U;
    s_rtc_base.minute = 0U;
    s_rtc_base.second = 0U;
    days = avr_epoch_days(2000U, 1U, 1U);
    s_rtc_base.weekday = (uint8_t)(((days + 3UL) % 7UL) + 1UL);
    s_rtc_base_tick = g_avr_millis;
    s_rtc_valid = true;
    return HAL_OK;
}

/*
 * hal_rtc_deinit：清除软件 RTC 有效标志，后续读写返回 HAL_NOT_READY。
 */
int hal_rtc_deinit(void)
{
    s_rtc_valid = false;
    return HAL_OK;
}

/*
 * hal_rtc_set_time：设置软件 RTC 基准时间。校验年>=2000、月 1..12、日 1..31、
 * 时<=23、分/秒<=59；未初始化返回 HAL_NOT_READY，成功后重记 tick；上下文：主循环。
 */
int hal_rtc_set_time(const hal_rtc_time_t *time)
{
    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!s_rtc_valid) {
        return HAL_NOT_READY;
    }
    if (time->year < 2000U || time->month < 1U || time->month > 12U ||
        time->day < 1U || time->day > 31U || time->hour > 23U ||
        time->minute > 59U || time->second > 59U) {
        return HAL_INVALID_PARAM;
    }
    s_rtc_base = *time;
    s_rtc_base_tick = g_avr_millis;
    return HAL_OK;
}

/*
 * hal_rtc_get_time：读取当前软件时间。用 g_avr_millis 与基准 tick 之差 /1000
 * 得到经过秒数，再由 avr_rtc_apply_elapsed 展开；未初始化返回 HAL_NOT_READY。
 */
int hal_rtc_get_time(hal_rtc_time_t *time)
{
    uint32_t elapsed;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!s_rtc_valid) {
        return HAL_NOT_READY;
    }
    elapsed = (uint32_t)(g_avr_millis - s_rtc_base_tick) / 1000UL;
    avr_rtc_apply_elapsed(time, elapsed);
    return HAL_OK;
}

/*
 * hal_rtc_set_alarm：软件 RTC 无闹钟硬件，未初始化返回 HAL_NOT_READY，
 * 否则返回 HAL_NOT_SUPPORTED。
 */
int hal_rtc_set_alarm(hal_rtc_alarm_e alarm,
                                 const hal_rtc_alarm_config_t *config)
{
    HAL_UNUSED(alarm);
    HAL_UNUSED(config);
    if (!s_rtc_valid) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_rtc_disable_alarm：无闹钟功能，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_rtc_disable_alarm(hal_rtc_alarm_e alarm)
{
    HAL_UNUSED(alarm);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_rtc_get_timestamp：取当前时间并换算为 Unix 时间戳（秒），写入 *timestamp。
 * timestamp 为 NULL 返回 HAL_INVALID_PARAM；时间未就绪时透传错误码。
 */
int hal_rtc_get_timestamp(uint32_t *timestamp)
{
    hal_rtc_time_t time;
    int status;

    if (timestamp == NULL) {
        return HAL_INVALID_PARAM;
    }
    status = hal_rtc_get_time(&time);
    if (status != HAL_OK) {
        return status;
    }
    *timestamp = avr_epoch_days(time.year, time.month, time.day) * 86400UL +
                 (uint32_t)time.hour * 3600UL +
                 (uint32_t)time.minute * 60UL + (uint32_t)time.second;
    return HAL_OK;
}

/* ---------------- FLASH（仅读） ---------------- */
/*
 * hal_flash_init：登记片上 Flash 信息（32 KB、页/编程粒度 128 B），
 * 仅提供只读能力（HAL_FLASH_FLAG_READ）；返回 HAL_OK/HAL_ALREADY_INIT。
 */
int hal_flash_init(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    memset(&handle->info, 0, sizeof(handle->info));
    handle->info.start = 0U;
    handle->info.size = AVR_FLASH_SIZE;
    handle->info.erase_size = AVR_FLASH_PAGE_SIZE;
    handle->info.program_size = AVR_FLASH_PAGE_SIZE;
    handle->info.flags = HAL_FLASH_FLAG_READ;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_flash_deinit：复位 Flash 句柄；上下文：主循环。
 */
int hal_flash_deinit(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_flash_get_info：输出已登记的 Flash 信息；参数为空或未初始化返回错误。
 */
int hal_flash_get_info(hal_flash_t *handle, hal_flash_info_t *info)
{
    if (handle == NULL || info == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    *info = handle->info;
    return HAL_OK;
}

/*
 * hal_flash_read：从程序空间读数据。用 pgm_read_byte 按字节偏移访问 Flash，
 * 校验 length>0 且 address+length 不超过 32 KB。返回 HAL_INVALID_PARAM 或 HAL_OK。
 */
int hal_flash_read(hal_flash_t *handle, uintptr_t address,
                              void *buffer, size_t length)
{
    uint8_t *dest = (uint8_t *)buffer;
    size_t i;

    if (handle == NULL || buffer == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (length == 0U || address > AVR_FLASH_SIZE ||
        length > (size_t)(AVR_FLASH_SIZE - address)) {
        return HAL_INVALID_PARAM;
    }
    for (i = 0U; i < length; i++) {
        dest[i] = pgm_read_byte((const uint8_t *)(uintptr_t)(address + i));
    }
    return HAL_OK;
}

/*
 * hal_flash_write：不支持写入。ATmega328P 的 SPM 指令只能在 bootloader 区执行，
 * 应用区无法自编程；参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_flash_write(hal_flash_t *handle, uintptr_t address,
                               const void *buffer, size_t length)
{
    HAL_UNUSED(address);
    HAL_UNUSED(buffer);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    /* ATmega328P 的 SPM 只能在 bootloader 区执行，应用区无法自编程。 */
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_flash_erase：不支持擦除，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_flash_erase(hal_flash_t *handle, uintptr_t address,
                               size_t length)
{
    HAL_UNUSED(address);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_flash_lock：Flash 锁定为无操作（无对应寄存器），返回 HAL_OK。
 */
int hal_flash_lock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * hal_flash_unlock：解锁为无操作，委托 hal_flash_lock。
 */
int hal_flash_unlock(hal_flash_t *handle)
{
    return hal_flash_lock(handle);
}

/* ---------------- CRC（软件） ---------------- */
/*
 * avr_crc_reflect：把 value 的低 bits 位做位反转，用于 CRC 输入/输出反射；
 * 返回反转后的值；纯计算。
 */
static uint32_t avr_crc_reflect(uint32_t value, uint8_t bits)
{
    uint32_t result = 0U;
    uint8_t i;

    for (i = 0U; i < bits; i++) {
        if ((value & 1UL) != 0UL) {
            result |= (1UL << (bits - 1U - i));
        }
        value >>= 1;
    }
    return result;
}

/*
 * avr_crc_software：按位计算 CRC，支持 8/16/32 位宽。
 * 依 config 取掩码与最高位 top，初值按掩码对齐；逐字节（可选 input_reverse）
 * 异或进高位后做 8 次移位/多项式异或；最后可选 output_reverse 并异或 xor_output。
 * 返回掩码后的 CRC 值；上下文：主循环。
 */
static uint32_t avr_crc_software(const hal_crc_config_t *config, const uint8_t *data,
                                 size_t length)
{
    uint32_t mask = (config->width == 32U) ? 0xFFFFFFFFUL
                                           : ((1UL << config->width) - 1UL);
    uint32_t top = 1UL << ((uint32_t)config->width - 1U);
    uint32_t crc = config->initial_value & mask;
    size_t i;

    for (i = 0U; i < length; i++) {
        uint8_t byte = data[i];
        uint8_t bit;

        if (config->input_reverse) {
            byte = (uint8_t)avr_crc_reflect(byte, 8U);
        }
        crc ^= ((uint32_t)byte << ((uint32_t)config->width - 8U));
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & top) != 0UL) {
                crc = (crc << 1) ^ config->polynomial;
            } else {
                crc <<= 1;
            }
        }
        crc &= mask;
    }
    if (config->output_reverse) {
        crc = avr_crc_reflect(crc, (uint8_t)config->width);
    }
    return (crc ^ config->xor_output) & mask;
}

/*
 * hal_crc_init：校验位宽为 8/16/32 后保存配置；非法返回 HAL_INVALID_PARAM。
 */
int hal_crc_init(hal_crc_t *handle, const hal_crc_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->width != HAL_CRC_WIDTH_8 && config->width != HAL_CRC_WIDTH_16 &&
        config->width != HAL_CRC_WIDTH_32) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    handle->config = *config;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_crc_reset：软件 CRC 无硬件状态，空操作，返回 HAL_OK。
 */
int hal_crc_reset(hal_crc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_OK;
}

/*
 * hal_crc_calculate：调用软件实现计算 CRC 并写入 *result；参数为空返回 HAL_INVALID_PARAM。
 */
int hal_crc_calculate(hal_crc_t *handle, const void *data,
                                 size_t length, uint32_t *result)
{
    if (handle == NULL || data == NULL || result == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    *result = avr_crc_software(&handle->config, (const uint8_t *)data, length);
    return HAL_OK;
}

/*
 * hal_crc_deinit：复位 CRC 句柄；上下文：主循环。
 */
int hal_crc_deinit(hal_crc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/* ---------------- RNG（软件 LCG） ---------------- */
/*
 * hal_rng_init：用 hal_tick_get() 异或常量播种 s_rng_state，避免全 0 状态；
 * 返回 HAL_OK/HAL_ALREADY_INIT；上下文：主循环。
 */
int hal_rng_init(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    s_rng_state ^= (hal_tick_get() + 0x9E3779B9UL);
    if (s_rng_state == 0U) {
        s_rng_state = 0x12345678UL;
    }
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_rng_deinit：复位 RNG 句柄；上下文：主循环。
 */
int hal_rng_deinit(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_rng_get：执行一步 LCG（state = state*1664525+1013904223）并输出 32 位值。
 * 返回 HAL_OK；参数为空返回 HAL_INVALID_PARAM；非密码学安全。
 */
int hal_rng_get(hal_rng_t *handle, uint32_t *value)
{
    if (handle == NULL || value == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    s_rng_state = s_rng_state * 1664525UL + 1013904223UL;
    *value = s_rng_state;
    return HAL_OK;
}

/*
 * hal_rng_generate：用 LCG 循环填充任意长度缓冲区（按 4 字节块拷贝）；
 * 返回 HAL_OK；参数为空返回 HAL_INVALID_PARAM。
 */
int hal_rng_generate(hal_rng_t *handle, void *buffer, size_t length)
{
    uint8_t *output = (uint8_t *)buffer;
    size_t offset = 0U;

    if (handle == NULL || buffer == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    while (offset < length) {
        uint32_t value;
        size_t chunk;

        s_rng_state = s_rng_state * 1664525UL + 1013904223UL;
        value = s_rng_state;
        chunk = HAL_MIN(sizeof(value), length - offset);
        memcpy(output + offset, &value, chunk);
        offset += chunk;
    }
    return HAL_OK;
}

/* ---------------- PWR ---------------- */
/*
 * hal_pwr_init：电源模块初始化桩，无操作，返回 HAL_OK。
 */
int hal_pwr_init(void)
{
    return HAL_OK;
}

/*
 * hal_pwr_enter：进入低功耗模式。SLEEP→IDLE、STOP→STANDBY、STANDBY→PWR_DOWN；
 * sleep_enable/sleep_cpu/sleep_disable 依次执行，任一使能中断可唤醒。
 * 返回 HAL_OK；上下文：主循环，配置非法返回 HAL_INVALID_PARAM。
 */
int hal_pwr_enter(const hal_pwr_config_t *config)
{
    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    switch (config->mode) {
    case HAL_PWR_MODE_SLEEP:
        set_sleep_mode(SLEEP_MODE_IDLE);
        break;
    case HAL_PWR_MODE_STOP:
        set_sleep_mode(SLEEP_MODE_STANDBY);
        break;
    case HAL_PWR_MODE_STANDBY:
        set_sleep_mode(SLEEP_MODE_PWR_DOWN);
        break;
    default:
        return HAL_INVALID_PARAM;
    }
    sleep_enable();
    sleep_cpu();
    sleep_disable();
    return HAL_OK;
}

/*
 * hal_pwr_get_status：输出复位标志（MCUSR），wakeup_flags 固定为 0；
 * status 为 NULL 返回 HAL_INVALID_PARAM。
 */
int hal_pwr_get_status(hal_pwr_status_t *status)
{
    if (status == NULL) {
        return HAL_INVALID_PARAM;
    }
    memset(status, 0, sizeof(*status));
    status->reset_flags = MCUSR;
    status->wakeup_flags = 0U;
    return HAL_OK;
}

/*
 * hal_pwr_clear_flags：写 MCUSR=0 清除全部复位标志；返回 HAL_OK。
 */
int hal_pwr_clear_flags(void)
{
    MCUSR = 0U;
    return HAL_OK;
}

/* ---------------- ADC ---------------- */
/*
 * hal_adc_init：初始化 ADC（仅一个，id 必须为 0）。
 * 寄存器：ADMUX 置 REFS0 选择 AVcc 参考；ADCSRA 置 ADEN 使能，
 * ADPS2..0=111 选择 /128 预分频（16 MHz 下约 125 kHz ADC 时钟）。
 * 返回 HAL_OK/HAL_ALREADY_INIT/HAL_NOT_SUPPORTED；上下文：主循环。
 */
int hal_adc_init(hal_adc_t *handle, const hal_adc_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->id != 0U) {
        return HAL_NOT_SUPPORTED;   /* AVR 仅有一个 ADC */
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    ADMUX = (uint8_t)(1U << REFS0);             /* AVcc 参考 */
    ADCSRA = (uint8_t)((1U << ADEN) | (1U << ADPS2) | (1U << ADPS1) | (1U << ADPS0));
    handle->config = *config;
    handle->dma = NULL;
    handle->callback = NULL;
    handle->user_data = NULL;
    return avr_base_init(&handle->base, NULL);
}

/*
 * hal_adc_deinit：写 ADCSRA=0 关闭 ADC，并复位句柄；上下文：主循环。
 */
int hal_adc_deinit(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    ADCSRA = 0U;
    avr_base_reset(&handle->base);
    return HAL_OK;
}

/*
 * hal_adc_config_channel：校验通道号（<=15）；实际通道在 hal_adc_read 时写入 ADMUX 低 4 位。
 * 返回 HAL_OK/HAL_INVALID_PARAM；上下文：主循环。
 */
int hal_adc_config_channel(hal_adc_t *handle,
                                      const hal_adc_channel_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (config->channel > 15U) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/*
 * hal_adc_start：置 ADCSRA 的 ADEN 使能 ADC；返回 HAL_OK。
 */
int hal_adc_start(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    ADCSRA |= (uint8_t)(1U << ADEN);
    return HAL_OK;
}

/*
 * hal_adc_stop：清 ADCSRA 的 ADEN 关闭 ADC；返回 HAL_OK。
 */
int hal_adc_stop(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    ADCSRA &= (uint8_t)~(1U << ADEN);
    return HAL_OK;
}

/*
 * hal_adc_read：单次转换读取。ADMUX 低 4 位选通道（保留高 4 位参考/对齐设置），
 * 置 ADSC 启动，轮询直到 ADSC 由硬件清零，再读 ADC 数据寄存器。
 * 超时（0 视为 1 ms）置 base.error 并返回 HAL_TIMEOUT；上下文：主循环，阻塞。
 */
int hal_adc_read(hal_adc_t *handle, uint8_t channel,
                            uint32_t *value, uint32_t timeout)
{
    uint32_t start;
    uint32_t effective;

    if (handle == NULL || value == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    if (channel > 15U) {
        return HAL_INVALID_PARAM;
    }
    ADMUX = (uint8_t)((ADMUX & 0xF0U) | (channel & 0x0FU));
    ADCSRA |= (uint8_t)(1U << ADSC);
    start = g_avr_millis;
    effective = (timeout == 0U) ? 1U : timeout;
    while ((ADCSRA & (uint8_t)(1U << ADSC)) != 0U) {
        if (avr_timeout(start, effective)) {
            handle->base.error = HAL_TIMEOUT;
            return HAL_TIMEOUT;
        }
    }
    *value = (uint32_t)ADC;
    return HAL_OK;
}

/*
 * hal_adc_start_it：置 ADIE|ADEN 开启转换完成中断；本文件未定义 ADC 中断向量，
 * 需应用自行提供 ISR 并读取 ADC。返回 HAL_OK；上下文：主循环。
 */
int hal_adc_start_it(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    ADCSRA |= (uint8_t)((1U << ADIE) | (1U << ADEN));
    return HAL_OK;
}

/*
 * hal_adc_start_dma：AVR 无 DMA，参数未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_adc_start_dma(hal_adc_t *handle, uint32_t *buffer,
                                 size_t length)
{
    HAL_UNUSED(buffer);
    HAL_UNUSED(length);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_adc_calibrate：AVR ADC 无硬件校准，空操作返回 HAL_OK。
 */
int hal_adc_calibrate(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (avr_base_check(&handle->base) != HAL_OK) {
        return HAL_NOT_READY;
    }
    /* AVR ADC 无硬件校准，首次转换会自动完成采样保持初始化。 */
    return HAL_OK;
}

/*
 * hal_adc_get_max_value：10 位 ADC，返回 1023；未初始化返回 0。
 */
uint32_t hal_adc_get_max_value(hal_adc_t *handle)
{
    if (handle == NULL || handle->base.state == HAL_STATE_RESET) {
        return 0U;
    }
    return 1023U;
}

/* ---------------- 不支持的外设（仅满足链接） ---------------- */
/*
 * hal_dma_init：AVR 无 DMA 控制器；config 未使用，返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_init(hal_dma_t *handle, const hal_dma_config_t *config)
{
    HAL_UNUSED(config);
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_deinit：AVR 无 DMA；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_deinit(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_start：AVR 无 DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_start(hal_dma_t *handle, uintptr_t src,
                             uintptr_t dst, size_t length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(src);
    HAL_UNUSED(dst);
    HAL_UNUSED(length);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_stop：AVR 无 DMA；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_stop(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_suspend：AVR 无 DMA；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_suspend(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_resume：AVR 无 DMA；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dma_resume(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dma_get_remaining：AVR 无 DMA；恒返回 0。
 */
size_t hal_dma_get_remaining(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return 0U;
}

/*
 * hal_i2s_init：AVR 无 I2S；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_init(hal_i2s_t *handle, const hal_i2s_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_deinit：AVR 无 I2S；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_deinit(hal_i2s_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_transmit：AVR 无 I2S；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_transmit(hal_i2s_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_receive：AVR 无 I2S；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_receive(hal_i2s_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_transmit_dma：AVR 无 I2S/DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_transmit_dma(hal_i2s_t *handle, const void *data,
                                    size_t length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_receive_dma：AVR 无 I2S/DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_receive_dma(hal_i2s_t *handle, void *data,
                                   size_t length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_i2s_abort：AVR 无 I2S；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_i2s_abort(hal_i2s_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_init：AVR 无 CAN 控制器；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_init(hal_can_t *handle, const hal_can_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_deinit：AVR 无 CAN；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_deinit(hal_can_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_start：AVR 无 CAN；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_start(hal_can_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_stop：AVR 无 CAN；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_stop(hal_can_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_transmit：AVR 无 CAN；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_transmit(hal_can_t *handle, const hal_can_frame_t *frame,
                                uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(frame);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_receive：AVR 无 CAN；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_receive(hal_can_t *handle, hal_can_frame_t *frame,
                               uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(frame);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_transmit_it：AVR 无 CAN；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_transmit_it(hal_can_t *handle,
                                   const hal_can_frame_t *frame)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(frame);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_add_filter：AVR 无 CAN；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_add_filter(hal_can_t *handle,
                                  const hal_can_filter_t *filter)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(filter);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_can_clear_filters：AVR 无 CAN；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_can_clear_filters(hal_can_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_init：AVR 无 DAC；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_init(hal_dac_t *handle, const hal_dac_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_deinit：AVR 无 DAC；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_deinit(hal_dac_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_start：AVR 无 DAC；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_start(hal_dac_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_stop：AVR 无 DAC；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_stop(hal_dac_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_write：AVR 无 DAC；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_write(hal_dac_t *handle, uint32_t value)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(value);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_dac_write_dma：AVR 无 DAC/DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_dac_write_dma(hal_dac_t *handle, const uint32_t *buffer,
                                 size_t length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(buffer);
    HAL_UNUSED(length);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_opamp_init：AVR 无运放外设；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_opamp_init(hal_opamp_t *handle,
                              const hal_opamp_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_opamp_start：AVR 无运放外设；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_opamp_start(hal_opamp_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_opamp_stop：AVR 无运放外设；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_opamp_stop(hal_opamp_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_init：AVR 无 QSPI；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_init(hal_qspi_t *handle, const hal_qspi_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_deinit：AVR 无 QSPI；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_deinit(hal_qspi_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_command：AVR 无 QSPI；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_command(hal_qspi_t *handle,
                                const hal_qspi_command_t *command)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(command);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_transmit：AVR 无 QSPI；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_transmit(hal_qspi_t *handle, const void *data,
                                 size_t length, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_receive：AVR 无 QSPI；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_receive(hal_qspi_t *handle, void *data,
                                size_t length, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_memory_map：AVR 无 QSPI；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_memory_map(hal_qspi_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_qspi_memory_unmap：AVR 无 QSPI；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_qspi_memory_unmap(hal_qspi_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_init：AVR 无 SDIO；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_init(hal_sdio_t *handle, const hal_sdio_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_deinit：AVR 无 SDIO；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_deinit(hal_sdio_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_read：AVR 无 SDIO；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_read(hal_sdio_t *handle, uint32_t block,
                             void *buffer, size_t block_count, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(block);
    HAL_UNUSED(buffer);
    HAL_UNUSED(block_count);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_write：AVR 无 SDIO；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_write(hal_sdio_t *handle, uint32_t block,
                              const void *buffer, size_t block_count, uint32_t timeout)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(block);
    HAL_UNUSED(buffer);
    HAL_UNUSED(block_count);
    HAL_UNUSED(timeout);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_read_dma：AVR 无 SDIO/DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_read_dma(hal_sdio_t *handle, uint32_t block,
                                 void *buffer, size_t block_count)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(block);
    HAL_UNUSED(buffer);
    HAL_UNUSED(block_count);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_sdio_write_dma：AVR 无 SDIO/DMA；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_sdio_write_dma(hal_sdio_t *handle, uint32_t block,
                                  const void *buffer, size_t block_count)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(block);
    HAL_UNUSED(buffer);
    HAL_UNUSED(block_count);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_init：AVR 无 USB 控制器；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_init(hal_usb_t *handle, const hal_usb_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_deinit：AVR 无 USB；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_deinit(hal_usb_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_start：AVR 无 USB；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_start(hal_usb_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_stop：AVR 无 USB；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_stop(hal_usb_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_connect：AVR 无 USB；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_connect(hal_usb_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_usb_disconnect：AVR 无 USB；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_usb_disconnect(hal_usb_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_init：AVR 无以太网 MAC；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_init(hal_eth_t *handle, const hal_eth_config_t *config)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(config);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_deinit：AVR 无以太网；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_deinit(hal_eth_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_start：AVR 无以太网；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_start(hal_eth_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_stop：AVR 无以太网；恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_stop(hal_eth_t *handle)
{
    HAL_UNUSED(handle);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_transmit：AVR 无以太网；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_transmit(hal_eth_t *handle, const void *data,
                                size_t length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(data);
    HAL_UNUSED(length);
    return HAL_NOT_SUPPORTED;
}

/*
 * hal_eth_receive：AVR 无以太网；参数未使用，恒返回 HAL_NOT_SUPPORTED。
 */
int hal_eth_receive(hal_eth_t *handle, void *buffer,
                               size_t buffer_size, size_t *received_length)
{
    HAL_UNUSED(handle);
    HAL_UNUSED(buffer);
    HAL_UNUSED(buffer_size);
    HAL_UNUSED(received_length);
    return HAL_NOT_SUPPORTED;
}

/* ---------------- 能力查询 ---------------- */
/*
 * hal_get_capabilities：返回外设能力掩码。FLASH 仅支持只读（HAL_FLASH_FLAG_READ），
 * 其余外设（无 DMA/IT 传输）返回 0；instance 未使用；上下文：主循环。
 */
uint32_t hal_get_capabilities(hal_device_type_e type, uint8_t instance)
{
    HAL_UNUSED(instance);
    if (type == HAL_DEVICE_FLASH) {
        return HAL_FLASH_FLAG_READ;
    }
    /* AVR 平台不支持 DMA/IT 外设传输，统一返回 0。 */
    return 0U;
}


