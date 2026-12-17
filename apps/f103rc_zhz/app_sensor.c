/*
 * app_sensor.c - 四路 NTC 3950 100K 测温（PA4/PA5/PA6/PA7）
 *
 * 每 100ms 采一轮：8 次平均 -> 阻值换算 -> 温度 -> 一阶滤波；
 * 连续 5 轮超范围才判故障，避免插拔瞬间误报。
 */

#include "app_sensor.h"

#include "app_cfg.h"

#include "common.h"
#include "hal_adc.h"
#include "hal_gpio.h"
#include "log.h"
#include "ros.h"

/* 采样通道（PA4..PA7）与 ADC 参数 */
#define SENSOR_ADC_ID       0U
#define SENSOR_CH_BASE      4U          /* PA4 */
#define SENSOR_SAMPLE_MS    100U
#define SENSOR_AVG_TIMES    8U
#define SENSOR_ERR_LATCH    5U          /* 连续故障次数后锁存 */
#define SENSOR_STACK_SIZE   1024U

/* 分压与 NTC 参数 */
#define SENSOR_SUPPLY_V     3.3f
#define SENSOR_VREF_V       3.3f
#define SENSOR_PULL_OHM     100000.0f   /* 下端分压电阻（接 GND） */
#define SENSOR_R0_OHM       100000.0f   /* 25℃ 标称阻值 */
#define SENSOR_BETA         3950.0f
#define SENSOR_T0_K         298.15f

/* 换算结果标记 */
#define SENSOR_OPEN         INT32_MIN
#define SENSOR_SHORT        INT32_MAX

static hal_adc_t    s_adc;
static ros_task_t   s_task;
static uint8_t      s_stack[SENSOR_STACK_SIZE];

static int16_t      s_temp[APP_NTC_COUNT];
static uint8_t      s_err[APP_NTC_COUNT];
static uint8_t      s_err_cnt[APP_NTC_COUNT];

/* 自然对数（float）：位分解 + atanh 级数，避免链接 libm */
static float sensor_ln(float x)
{
    union {
        float    f;
        uint32_t u;
    } v;
    float m;
    float y;
    float y2;
    int   e;

    if (x <= 0.0f) {
        return 0.0f;
    }
    v.f = x;
    e = (int)((v.u >> 23) & 0xFFU) - 127;
    v.u = (v.u & 0x007FFFFFU) | 0x3F800000U;    /* 尾数规约到 [1,2) */
    m = v.f;

    y = (m - 1.0f) / (m + 1.0f);
    y2 = y * y;
    return (((float)e + 2.885390082f * y *
             (1.0f + y2 * (0.3333333333f + y2 * 0.2f))) * 0.69314718056f);
}

/* ADC 码值 -> 0.1℃；开路/短路返回标记值 */
static int32_t sensor_code_to_tenths(uint32_t code, uint32_t full)
{
    float v;
    float r;
    float inv_t;

    if (code == 0U) {
        return SENSOR_OPEN;
    }
    if (code >= (full - 2U)) {
        return SENSOR_SHORT;
    }

    v = (float)code / (float)full;                 /* 节点电压 / VREF */
    /* 3.3V -- NTC -- 节点 -- 100k -- GND：R = 100k * (1/v - 1) */
    r = SENSOR_PULL_OHM * ((1.0f / v) - 1.0f);

    inv_t = (1.0f / SENSOR_T0_K) + (sensor_ln(r / SENSOR_R0_OHM) / SENSOR_BETA);
    return (int32_t)(((1.0f / inv_t) - 273.15f) * 10.0f);
}

static int16_t sensor_calibration(uint8_t idx)
{
    const app_cfg_t *cfg = app_cfg();

    switch (idx) {
    case APP_NTC_A: return cfg->cal_a;
    case APP_NTC_B: return cfg->cal_b;
    case APP_NTC_C: return cfg->cal_c;
    default:        return cfg->cal_h;
    }
}

/* 单通道采样 + 换算 + 滤波 */
static void sensor_sample_channel(uint8_t idx, uint32_t full)
{
    uint32_t sum = 0U;
    uint32_t i;
    int32_t t;

    for (i = 0U; i < SENSOR_AVG_TIMES; i++) {
        uint32_t code = 0U;

        (void)hal_adc_read(&s_adc, (uint8_t)(SENSOR_CH_BASE + idx), &code,
                           HAL_ADC_TIMEOUT_DEFAULT);
        sum += code;
    }

    t = sensor_code_to_tenths(sum / SENSOR_AVG_TIMES, full);
    if ((t == SENSOR_OPEN) || (t == SENSOR_SHORT)) {
        uint8_t type = (t == SENSOR_OPEN) ? 1U : 2U;    /* 1 开路 / 2 短路 */

        if (s_err_cnt[idx] < SENSOR_ERR_LATCH) {
            s_err_cnt[idx]++;
        }
        if (s_err_cnt[idx] >= SENSOR_ERR_LATCH) {
            s_err[idx] = type;
        }
        return;                     /* 保留上一次有效温度 */
    }

    s_err_cnt[idx] = 0U;
    s_err[idx] = 0U;

    t += sensor_calibration(idx);
    if (s_temp[idx] == 0) {         /* 首次采样直接采用 */
        s_temp[idx] = (int16_t)t;
    } else {
        /* 一阶滤波：新值占 1/4，抑制噪声又不至于太迟钝 */
        s_temp[idx] = (int16_t)(((int32_t)s_temp[idx] * 3 + t) / 4);
    }
}

static void sensor_entry(void *arg)
{
    uint32_t full = hal_adc_get_max_value(&s_adc);
    uint8_t i;

    (void)arg;

    if (full == 0U) {
        full = 4095U;
    }

    for (;;) {
        for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
            sensor_sample_channel(i, full);
        }
        ros_sleep_ms(SENSOR_SAMPLE_MS);
    }
}

void app_sensor_init(void)
{
    hal_adc_config_t cfg;
    uint8_t i;

    for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
        hal_gpio_config_t gpio;

        gpio.mode = HAL_GPIO_MODE_ANALOG;
        gpio.output = HAL_GPIO_OUTPUT_PP;
        gpio.pull = HAL_GPIO_NOPULL;
        gpio.speed = HAL_GPIO_SPEED_LOW;
        gpio.alternate = 0U;
        gpio.initial_level = HAL_GPIO_LOW;
        (void)hal_gpio_init(HAL_PIN(0, (uint8_t)(SENSOR_CH_BASE + i)), &gpio);
        s_temp[i] = 0;
        s_err[i] = 0U;
        s_err_cnt[i] = 0U;
    }

    cfg.id = SENSOR_ADC_ID;
    cfg.resolution = HAL_ADC_RESOLUTION_12BIT;
    cfg.alignment = HAL_ADC_ALIGN_RIGHT;
    cfg.trigger = HAL_ADC_TRIGGER_SOFTWARE;
    cfg.channel_count = 1U;
    if (hal_adc_init(&s_adc, &cfg) != HAL_OK) {
        LOG_ERROR("sensor", "adc init failed");
        return;
    }
    (void)hal_adc_calibrate(&s_adc);

    (void)ros_task_create(&s_task, "ntc", 3U, sensor_entry, NULL,
                          s_stack, sizeof(s_stack));
    LOG_INFO("sensor", "4x NTC3950-100K ready (PA4..PA7)");
}

void app_sensor_get(int16_t temp[APP_NTC_COUNT], uint8_t err[APP_NTC_COUNT])
{
    uint8_t i;

    if (temp != NULL) {
        for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
            temp[i] = s_temp[i];
        }
    }
    if (err != NULL) {
        for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
            err[i] = s_err[i];
        }
    }
}

bool app_sensor_has_error(void)
{
    uint8_t i;

    for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
        if (s_err[i] != 0U) {
            return true;
        }
    }
    return false;
}
