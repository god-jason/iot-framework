#include "led.h"
#include "hal.h"
#include "ros.h"
#include "common.h"

/*
 * 初始化 LED：配置为推挽输出，并将初始电平置为“熄灭”状态。
 * led：驱动句柄；pin：GPIO 引脚；active_level：点亮电平（非 0 表示高电平点亮）。
 * 返回 0 成功；句柄为空或 GPIO 初始化失败返回 -1。
 */
int led_init(led_t *led, uint8_t pin, uint8_t active_level)
{
    hal_gpio_config_t cfg;

    if (led == NULL) {
        return -1;
    }
    led->pin = pin;
    led->active_level = active_level;
    led->state = 0;

    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_NOPULL;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0;
    cfg.initial_level = (active_level != 0) ? HAL_GPIO_LOW : HAL_GPIO_HIGH;
    if (hal_gpio_init(HAL_PIN(0, pin), &cfg) != HAL_OK) {
        return -1;
    }
    return led_off(led);
}

/*
 * 点亮 LED：输出有效电平并记录状态。
 * led：驱动句柄。返回 0 成功；句柄为空或 GPIO 写失败返回 -1。
 */
int led_on(led_t *led)
{
    if (led == NULL) {
        return -1;
    }
    led->state = 1;
    return (hal_gpio_write(HAL_PIN(0, led->pin),
                            (led->active_level != 0) ? HAL_GPIO_HIGH : HAL_GPIO_LOW) == HAL_OK)
           ? 0 : -1;
}

/*
 * 熄灭 LED：输出无效电平并记录状态。
 * led：驱动句柄。返回 0 成功；句柄为空或 GPIO 写失败返回 -1。
 */
int led_off(led_t *led)
{
    if (led == NULL) {
        return -1;
    }
    led->state = 0;
    return (hal_gpio_write(HAL_PIN(0, led->pin),
                            (led->active_level != 0) ? HAL_GPIO_LOW : HAL_GPIO_HIGH) == HAL_OK)
           ? 0 : -1;
}

/*
 * 翻转 LED 状态：按当前 state 决定调用点亮或熄灭。
 * led：驱动句柄。返回 0 成功；句柄为空或 GPIO 写失败返回 -1。
 */
int led_toggle(led_t *led)
{
    if (led == NULL) {
        return -1;
    }
    LOG_INFO("led", "toggle");   /* toggle led */
    return (led->state) ? led_off(led) : led_on(led);
}
