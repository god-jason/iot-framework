/*
 * app_device.c - STM32F103CBT6 应用级设备初始化
 *
 * 板载 LED（PC13）、PWM/风扇/步进注册与 1Hz 心跳任务。
 * 纯寄存器实现，不依赖 STM32Cube HAL。
 */

#include "app_device.h"

#include "board.h"
#include "ros.h"
#include "log.h"
#include "fan.h"
#include "stepper.h"

#include "stm32f10x.h"

/* ==========================================================================
 * 风扇 / 步进
 * ========================================================================== */

/* 风扇调速复用 TIM2_CH1 / PA0，25kHz 为常见 4 线风扇 PWM 频率。
 * 档位 0 停止输出；1~1000 映射到 0.1%~100% 占空比。 */
#define FAN_PWM_FREQ  25000U

static hal_pwm_t s_fan_pwm;
static fan_t s_fan;

static int fan_set_duty(void *ctx, uint16_t duty)
{
    hal_pwm_t *pwm = (hal_pwm_t *)ctx;

    if (duty == 0U) {
        if (pwm->base.state == HAL_STATE_RESET) {
            return 0;                               /* 未初始化：无需停止 */
        }
        (void)hal_pwm_set_duty(pwm, 0U);            /* 同步配置里的占空比 */
        return (hal_pwm_stop(pwm) == HAL_OK) ? 0 : -1;
    }
    if (pwm->base.state == HAL_STATE_RESET) {
        pwm->config.frequency = FAN_PWM_FREQ;
        pwm->config.duty = 0U;
        if (hal_pwm_init(pwm, &pwm->config) != HAL_OK) {
            return -1;
        }
    }
    if (hal_pwm_set_duty(pwm, (uint32_t)duty * 10U) != HAL_OK) {
        return -1;
    }
    return (hal_pwm_start(pwm) == HAL_OK) ? 0 : -1;
}

static void app_fan_init(void)
{
    static const fan_ops_t ops = { fan_set_duty, &s_fan_pwm };

    /* 只记录默认配置，硬件初始化延迟到 fan 首次设置转速时 */
    s_fan_pwm.config.id = 1U;                     /* TIM2 */
    s_fan_pwm.config.channel = 1U;
    s_fan_pwm.config.frequency = 1000U;
    s_fan_pwm.config.duty = 0U;
    s_fan_pwm.config.polarity = HAL_PWM_POLARITY_HIGH;

    (void)fan_init(&s_fan, &ops);
}

/* 步进电机：STEP=PA4，DIR=PA5 */
#define STEPPER_STEP_PIN   HAL_PIN(0, 4)    /* PA4: STEP 脉冲 */
#define STEPPER_DIR_PIN    HAL_PIN(0, 5)    /* PA5: DIR 方向 */

static stepper_t s_stepper;

/* DWT 周期计数器用于微秒延时（SysTick 已被内核占用） */
static void dwt_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

static void dwt_delay_us(uint32_t us)
{
    uint32_t start = DWT->CYCCNT;
    uint32_t cycles = us * (SystemCoreClock / 1000000U);

    while ((DWT->CYCCNT - start) < cycles) {
    }
}

static int stepper_set_dir(void *ctx, uint8_t dir)
{
    (void)ctx;
    return (hal_gpio_write(STEPPER_DIR_PIN,
                           (dir != 0U) ? HAL_GPIO_HIGH : HAL_GPIO_LOW) == HAL_OK)
               ? 0 : -1;
}

static void stepper_delay_us(void *ctx, uint32_t us)
{
    (void)ctx;
    dwt_delay_us(us);
}

static int stepper_step(void *ctx)
{
    (void)ctx;
    (void)hal_gpio_write(STEPPER_STEP_PIN, HAL_GPIO_HIGH);
    dwt_delay_us(2U);                               /* 2us 脉冲宽度 */
    (void)hal_gpio_write(STEPPER_STEP_PIN, HAL_GPIO_LOW);
    return 0;
}

static const stepper_ops_t s_stepper_ops = {
    .set_dir = stepper_set_dir,
    .step = stepper_step,
    .delay_us = stepper_delay_us,
    .ctx = NULL
};

static void app_stepper_init(void)
{
    dwt_init();
    (void)hal_gpio_config_output(STEPPER_STEP_PIN, HAL_GPIO_LOW);
    (void)hal_gpio_config_output(STEPPER_DIR_PIN, HAL_GPIO_LOW);

    if (stepper_init(&s_stepper, &s_stepper_ops) == 0) {
        /* 默认加减速：最高 400 步/s，起停 100，加速度 800 步/s² */
        (void)stepper_set_ramp(&s_stepper, 400U, 100U, 800U, 800U);
    }
}

/* ==========================================================================
 * 板载 LED 与心跳任务
 * ========================================================================== */

/* 板载 LED（PC13，低电平点亮） */
#define APP_LED_PIN  13U

static void app_led_init(void)
{
    RCC->APB2ENR |= (1UL << 4);     /* IOPCEN */

    /* PC13 属于 CRH，位段 [23:20]：MODE=10(2MHz 输出) CNF=00(推挽) */
    GPIOC->CRH &= ~(0x0FUL << ((APP_LED_PIN - 8U) * 4U));
    GPIOC->CRH |=  (0x02UL << ((APP_LED_PIN - 8U) * 4U));

    /* 低电平点亮，初始置高 = 灭 */
    GPIOC->BSRR = (1UL << APP_LED_PIN);
}

static void app_led_toggle(void)
{
    GPIOC->ODR ^= (1UL << APP_LED_PIN);
}

/* 心跳任务：板载 LED 1Hz 闪烁 */
static ros_task_t s_blink_task;
static uint8_t    s_blink_stack[BOARD_BLINK_STACK_SIZE];

static void blink_entry(void *arg)
{
    (void)arg;

    for (;;) {
        app_led_toggle();
        ros_sleep_ms(500U);
    }
}

/* ==========================================================================
 * 继电器测试（PC7 / PC6 / PB15 / PB14 / PB13）：依次吸合 → 断开
 * ========================================================================== */

#define APP_RELAY_COUNT        5U
#define APP_RELAY_ON_MS        1000U    /* 单个继电器吸合时长 */
#define APP_RELAY_GAP_MS       500U     /* 相邻继电器之间的间隔 */
#define APP_IO_TEST_STACK_SIZE 512U     /* 任务内要打日志（printf），栈不能太小 */

/* 继电器模块的有效电平：常见模块为低有效，按实物改成 HAL_GPIO_LOW */
#define APP_RELAY_ON_LEVEL     HAL_GPIO_HIGH
#define APP_RELAY_OFF_LEVEL    HAL_GPIO_LOW

static const uint16_t s_relay_pins[APP_RELAY_COUNT] = {
    HAL_PIN(2, 7),      /* PC7  */
    HAL_PIN(2, 6),      /* PC6  */
    HAL_PIN(1, 15),     /* PB15 */
    HAL_PIN(1, 14),     /* PB14 */
    HAL_PIN(1, 13),     /* PB13 */
};

static const char *const s_relay_names[APP_RELAY_COUNT] = {
    "PC7", "PC6", "PB15", "PB14", "PB13"
};

static ros_task_t s_relay_task;
static uint8_t    s_relay_stack[APP_IO_TEST_STACK_SIZE];

static void relay_entry(void *arg)
{
    uint32_t i;

    (void)arg;

    for (;;) {
        for (i = 0; i < APP_RELAY_COUNT; i++) {
            LOG_INFO("relay", "%s ON", s_relay_names[i]);
            (void)hal_gpio_write(s_relay_pins[i], APP_RELAY_ON_LEVEL);
            ros_sleep_ms(APP_RELAY_ON_MS);
            (void)hal_gpio_write(s_relay_pins[i], APP_RELAY_OFF_LEVEL);
            LOG_INFO("relay", "%s OFF", s_relay_names[i]);
            ros_sleep_ms(APP_RELAY_GAP_MS);
        }
    }
}

/* ==========================================================================
 * 输入检测（PA15）：上拉输入，电平变化时打印日志
 * ========================================================================== */

#define APP_INPUT_PIN          HAL_PIN(0, 15)   /* PA15（需关闭 JTAG，见 board_init） */
#define APP_INPUT_POLL_MS      100U

static ros_task_t s_input_task;
static uint8_t    s_input_stack[APP_IO_TEST_STACK_SIZE];

static void input_entry(void *arg)
{
    hal_gpio_level_e level = HAL_GPIO_LOW;
    hal_gpio_level_e last  = HAL_GPIO_LOW;
    uint8_t first = 1U;

    (void)arg;

    for (;;) {
        if (hal_gpio_read(APP_INPUT_PIN, &level) == HAL_OK) {
            if (first != 0U || level != last) {
                LOG_INFO("input", "PA15=%u", (unsigned)(level == HAL_GPIO_HIGH));
                last = level;
                first = 0U;
            }
        }
        ros_sleep_ms(APP_INPUT_POLL_MS);
    }
}

void app_device_io_test_init(void)
{
    hal_gpio_config_t cfg;
    uint32_t i;

    /* 继电器：推挽输出，初始全部断开 */
    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_NOPULL;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0U;
    cfg.initial_level = APP_RELAY_OFF_LEVEL;
    for (i = 0; i < APP_RELAY_COUNT; i++) {
        if (hal_gpio_init(s_relay_pins[i], &cfg) != HAL_OK) {
            LOG_WARN("relay", "%s init failed", s_relay_names[i]);
        }
    }

    /* PA15：上拉输入 */
    cfg.mode = HAL_GPIO_MODE_INPUT;
    cfg.pull = HAL_GPIO_PULLUP;
    cfg.initial_level = HAL_GPIO_HIGH;
    if (hal_gpio_init(APP_INPUT_PIN, &cfg) != HAL_OK) {
        LOG_WARN("input", "PA15 init failed");
    }

    (void)ros_task_create(&s_relay_task, "relay", 2U, relay_entry, NULL,
                          s_relay_stack, sizeof(s_relay_stack));
    (void)ros_task_create(&s_input_task, "input", 3U, input_entry, NULL,
                          s_input_stack, sizeof(s_input_stack));
}

void app_device_init(void)
{
    app_led_init();

    /* 板级设备：风扇/步进（命令在 app_main.c 统一注册） */
    app_fan_init();
    app_stepper_init();

    /* 心跳：板载 LED 1Hz */
    (void)ros_task_create(&s_blink_task, "blink", 2U, blink_entry, NULL,
                          s_blink_stack, sizeof(s_blink_stack));
}
