#include "relay.h"
#include "hal.h"
#include "ros.h"
#include "common.h"

/* 初始化继电器控制引脚为推挽输出，并置为“关”状态。
 * pin：GPIO 编号；active_level：有效电平（非 0 表示高电平吸合）。
 * 初始电平取 active_level 的反相，避免上电瞬间误动作。
 * 返回 0 成功，-1 表示参数错误或 GPIO 初始化失败。
 */
int relay_init(relay_t *relay, uint8_t pin, uint8_t active_level)
{
    hal_gpio_config_t cfg;

    if (relay == NULL) {
        return -1;
    }
    relay->pin = pin;
    relay->active_level = active_level;

    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_NOPULL;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0;
    cfg.initial_level = (active_level != 0) ? HAL_GPIO_LOW : HAL_GPIO_HIGH;
    if (hal_gpio_init(HAL_PIN(0, pin), &cfg) != HAL_OK) {
        return -1;
    }
    return relay_off(relay);
}

/* 吸合继电器：按 active_level 输出有效电平。
 * 返回 0 成功，-1 表示参数错误或 GPIO 写失败。
 */
int relay_on(relay_t *relay)
{
    if (relay == NULL) {
        return -1;
    }
    LOG_INFO("relay", "on");
    return (hal_gpio_write(HAL_PIN(0, relay->pin),
                            (relay->active_level != 0) ? HAL_GPIO_HIGH : HAL_GPIO_LOW) == HAL_OK)
           ? 0 : -1;
}

/* 释放继电器：输出与 active_level 相反的电平。
 * 返回 0 成功，-1 表示参数错误或 GPIO 写失败。
 */
int relay_off(relay_t *relay)
{
    if (relay == NULL) {
        return -1;
    }
    return (hal_gpio_write(HAL_PIN(0, relay->pin),
                            (relay->active_level != 0) ? HAL_GPIO_LOW : HAL_GPIO_HIGH) == HAL_OK)
           ? 0 : -1;
}

/* 翻转继电器当前输出电平。
 * 返回 0 成功，-1 表示参数错误或 GPIO 翻转失败。
 */
int relay_toggle(relay_t *relay)
{
    if (relay == NULL) {
        return -1;
    }
    LOG_INFO("relay", "toggle");
    return (hal_gpio_toggle(HAL_PIN(0, relay->pin)) == HAL_OK) ? 0 : -1;
}
