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
#include "common.h"
#include "fan.h"
#include "hal_adc.h"
#include "hal_gpio.h"
#include "hal_pwm.h"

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

/* 步进电机已停用：PA4/PA5 改作 NTC 采样（见文件末尾的四路测温）。
 * 如需恢复步进，请先改 STEP/DIR 引脚或换用其它 GPIO。 */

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

/* ==========================================================================
 * 四路 NTC 3950 100K 测温（PA4 / PA5 / PA6 / PA7）
 *
 * 分压：5V -- NTC --+-- 100k -- GND，ADC 取中点（NTC 在高侧）。
 *   Vnode = 5 * R_pull / (R_ntc + R_pull)
 *   R_ntc = R_pull * (5 / Vnode - 1)
 *   T(K)  = 1 / (1/T0 + ln(R_ntc/R0) / B)
 * 注意：25℃ 时 Vnode = 2.5V，温度升高 R_ntc 变小、Vnode 上升，
 *       约 41℃ 起会超过 3.3V 参考而饱和（读到满量程，打印 SHORT）。
 * 为避免链接 libm，这里用位分解 + 反正切型级数实现快速自然对数，
 * 误差 <1e-4，对测温而言完全够用。
 * ========================================================================== */

#define NTC_COUNT          4U
#define NTC_ADC_ID         0U
#define NTC_SAMPLE_MS      1000U
#define NTC_STACK_SIZE     1024U

#define NTC_SUPPLY_V       5.0f         /* NTC 上端供电 */
#define NTC_VREF_V         3.3f         /* ADC 参考电压（VDDA） */
#define NTC_PULL_OHM       100000.0f    /* 下端分压电阻（接 GND） */
#define NTC_R0_OHM         100000.0f    /* 25℃ 标称阻值 */
#define NTC_BETA           3950.0f      /* B 值 */
#define NTC_T0_K           298.15f      /* 25℃ 开尔文 */

static const uint8_t s_ntc_ch[NTC_COUNT] = { 4U, 5U, 6U, 7U };  /* PA4..PA7 */
static const char *const s_ntc_name[NTC_COUNT] = { "PA4", "PA5", "PA6", "PA7" };

static hal_adc_t  s_ntc_adc;
static ros_task_t s_ntc_task;
static uint8_t    s_ntc_stack[NTC_STACK_SIZE];

/* 自然对数（float）：x = m * 2^e，m∈[1,2)，log2(m) 用 3 阶级数 */
static float ntc_ln(float x)
{
    union {
        float    f;
        uint32_t u;
    } v;
    float m;
    float y;
    float y2;
    float log2m;
    int   e;

    if (x <= 0.0f) {
        return 0.0f;
    }

    v.f = x;
    e = (int)((v.u >> 23) & 0xFFU) - 127;
    v.u = (v.u & 0x007FFFFFU) | 0x3F800000U;    /* 取尾数，规约到 [1,2) */
    m = v.f;

    /* log2(m) = 2/ln2 * atanh((m-1)/(m+1))，取前三项 */
    y = (m - 1.0f) / (m + 1.0f);
    y2 = y * y;
    log2m = 2.885390082f * y * (1.0f + y2 * (0.3333333333f + y2 * 0.2f));

    return ((float)e + log2m) * 0.69314718056f;
}

/* 由 ADC 码值换算成 0.1℃ 单位的温度；开路/短路返回 INT32 极值 */
static int32_t ntc_code_to_tenths(uint32_t code, uint32_t full)
{
    float v;
    float r;
    float inv_t;
    float t;

    if (code == 0U) {
        return INT32_MIN;                       /* 断路（NTC 未接） */
    }
    if (code >= full) {
        return INT32_MAX;                       /* 短路到 3.3V */
    }

    v = (float)code / (float)full;              /* 节点电压 / VREF */
    /* 5V -- NTC -- 节点 -- 100k -- GND：
     *   Vnode = 5 * 100k / (R + 100k)  =>  R = 100k * (5/Vnode - 1) */
    r = NTC_PULL_OHM * ((NTC_SUPPLY_V / NTC_VREF_V / v) - 1.0f);
    inv_t = (1.0f / NTC_T0_K) + (ntc_ln(r / NTC_R0_OHM) / NTC_BETA);
    t = (1.0f / inv_t) - 273.15f;

    return (int32_t)(t * 10.0f);
}

static void ntc_entry(void *arg)
{
    uint32_t raw[NTC_COUNT];
    char     buf[96];
    uint32_t full;
    uint32_t i;
    int      off;

    (void)arg;

    full = hal_adc_get_max_value(&s_ntc_adc);
    if (full == 0U) {
        full = 4095U;
    }

    for (;;) {
        off = 0;
        for (i = 0U; i < NTC_COUNT; i++) {
            int32_t t;

            raw[i] = 0U;
            (void)hal_adc_read(&s_ntc_adc, s_ntc_ch[i], &raw[i],
                               HAL_ADC_TIMEOUT_DEFAULT);
            t = ntc_code_to_tenths(raw[i], full);

            if (t == INT32_MIN) {
                off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                                "%s=OPEN ", s_ntc_name[i]);
            } else if (t == INT32_MAX) {
                off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                                "%s=SHORT ", s_ntc_name[i]);
            } else {
                uint32_t frac = (uint32_t)((t < 0) ? -t : t) % 10U;

                off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                                "%s=%d.%uC ", s_ntc_name[i], (int)(t / 10), frac);
            }
        }
        LOG_INFO("ntc", "%s", buf);
        ros_sleep_ms(NTC_SAMPLE_MS);
    }
}

void app_device_ntc_test_init(void)
{
    hal_adc_config_t cfg;
    uint32_t i;

    /* PA4..PA7 置模拟输入 */
    for (i = 0U; i < NTC_COUNT; i++) {
        hal_gpio_config_t gpio;

        gpio.mode = HAL_GPIO_MODE_ANALOG;
        gpio.output = HAL_GPIO_OUTPUT_PP;
        gpio.pull = HAL_GPIO_NOPULL;
        gpio.speed = HAL_GPIO_SPEED_LOW;
        gpio.alternate = 0U;
        gpio.initial_level = HAL_GPIO_LOW;
        (void)hal_gpio_init(HAL_PIN(0, s_ntc_ch[i]), &gpio);
    }

    cfg.id = NTC_ADC_ID;
    cfg.resolution = HAL_ADC_RESOLUTION_12BIT;
    cfg.alignment = HAL_ADC_ALIGN_RIGHT;
    cfg.trigger = HAL_ADC_TRIGGER_SOFTWARE;
    cfg.channel_count = 1U;                     /* 逐个通道读取 */
    if (hal_adc_init(&s_ntc_adc, &cfg) != HAL_OK) {
        LOG_WARN("ntc", "adc init failed");
        return;
    }
    (void)hal_adc_calibrate(&s_ntc_adc);

    (void)ros_task_create(&s_ntc_task, "ntc", 3U, ntc_entry, NULL,
                          s_ntc_stack, sizeof(s_ntc_stack));
}

void app_device_init(void)
{
    app_led_init();

    /* 板级设备：风扇（命令在 app_main.c 统一注册） */
    app_fan_init();

    /* 心跳：板载 LED 1Hz */
    (void)ros_task_create(&s_blink_task, "blink", 2U, blink_entry, NULL,
                          s_blink_stack, sizeof(s_blink_stack));
}
