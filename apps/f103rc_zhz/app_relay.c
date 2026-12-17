/*
 * app_relay.c - 5 路继电器输出
 *
 * 只做 GPIO 输出，业务判定（风扇/跳闸/报警/故障/开门）由 app_gui 负责。
 * 引脚见 app_relay.h；换成低电平吸合的模块时把 RELAY_ON_LEVEL 改成 HAL_GPIO_LOW。
 */

#include "app_relay.h"

#include "common.h"
#include "hal_gpio.h"
#include "log.h"

#define RELAY_ON_LEVEL      HAL_GPIO_HIGH
#define RELAY_OFF_LEVEL     HAL_GPIO_LOW

/* 顺序必须与 app_relay_e 一致 */
static const uint16_t s_relay_pins[APP_RELAY_COUNT] = {
    HAL_PIN(2, 7),      /* PC7  风扇 */
    HAL_PIN(2, 6),      /* PC6  故障跳闸 */
    HAL_PIN(1, 15),     /* PB15 高温跳闸 */
    HAL_PIN(1, 14),     /* PB14 超温报警 */
    HAL_PIN(1, 13),     /* PB13 开门跳闸 */
};

static const char *const s_relay_name[APP_RELAY_COUNT] = {
    "fan", "fault-trip", "over-trip", "over-alarm", "door-trip"
};

static bool s_relay_on[APP_RELAY_COUNT];

void app_relay_init(void)
{
    hal_gpio_config_t cfg;
    uint8_t i;

    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_NOPULL;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0U;
    cfg.initial_level = RELAY_OFF_LEVEL;

    for (i = 0U; i < (uint8_t)APP_RELAY_COUNT; i++) {
        s_relay_on[i] = false;
        if (hal_gpio_init(s_relay_pins[i], &cfg) != HAL_OK) {
            LOG_WARN("relay", "%s init failed", s_relay_name[i]);
        }
    }
    LOG_INFO("relay", "%u channels ready", (unsigned)APP_RELAY_COUNT);
}

void app_relay_set(app_relay_e relay, bool on)
{
    if (relay >= APP_RELAY_COUNT) {
        return;
    }
    if (s_relay_on[relay] == on) {
        return;
    }
    s_relay_on[relay] = on;
    (void)hal_gpio_write(s_relay_pins[relay], on ? RELAY_ON_LEVEL : RELAY_OFF_LEVEL);
}

bool app_relay_get(app_relay_e relay)
{
    if (relay >= APP_RELAY_COUNT) {
        return false;
    }
    return s_relay_on[relay];
}

void app_relay_all_off(void)
{
    uint8_t i;

    for (i = 0U; i < (uint8_t)APP_RELAY_COUNT; i++) {
        app_relay_set((app_relay_e)i, false);
    }
}
