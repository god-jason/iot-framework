#include "buzzer.h"
#include "hal.h"
#include "ros.h"
#include "common.h"

/*
 * 初始化蜂鸣器 GPIO。
 * 先按“不鸣叫”电平配置为推挽输出，避免上电瞬间误响，随后确保处于停止状态。
 * buzzer：驱动句柄；pin：GPIO 引脚；active_level：有效电平（非 0 表示高电平鸣叫）。
 * 返回 0 成功；句柄为空或 GPIO 配置失败返回 -1。
 */
int buzzer_init(buzzer_t *buzzer, uint16_t pin, uint8_t active_level)
{
    hal_gpio_level_e initial;

    if (buzzer == NULL) {
        return -1;
    }
    buzzer->pin = pin;
    buzzer->active_level = active_level;

    /* 先按"不鸣叫"电平配置为推挽输出，避免上电瞬间误响 */
    initial = (active_level != 0U) ? HAL_GPIO_LOW : HAL_GPIO_HIGH;
    if (hal_gpio_config_output(pin, initial) != HAL_OK) {
        return -1;
    }
    return buzzer_stop(buzzer);
}

/*
 * 启动蜂鸣器：输出有效电平。
 * buzzer：驱动句柄。返回 0 成功；句柄为空或 GPIO 写失败返回 -1。
 */
int buzzer_start(buzzer_t *buzzer)
{
    if (buzzer == NULL) {
        return -1;
    }
    LOG_INFO("buzzer", "beep on");
    return (hal_gpio_write(buzzer->pin,
                           (buzzer->active_level != 0U) ? HAL_GPIO_HIGH
                                                        : HAL_GPIO_LOW) == HAL_OK)
               ? 0 : -1;
}

/*
 * 停止蜂鸣器：输出无效电平。
 * buzzer：驱动句柄。返回 0 成功；句柄为空或 GPIO 写失败返回 -1。
 */
int buzzer_stop(buzzer_t *buzzer)
{
    if (buzzer == NULL) {
        return -1;
    }
    return (hal_gpio_write(buzzer->pin,
                           (buzzer->active_level != 0U) ? HAL_GPIO_LOW
                                                        : HAL_GPIO_HIGH) == HAL_OK)
               ? 0 : -1;
}

/*
 * 阻塞式鸣叫指定时长：启动 → 休眠 ms 毫秒 → 停止。
 * buzzer：驱动句柄；ms：鸣叫时长（毫秒）。
 * 返回 buzzer_stop() 的结果（0 成功，-1 失败）；句柄为空返回 -1。
 */
int buzzer_beep(buzzer_t *buzzer, uint32_t ms)
{
    if (buzzer == NULL) {
        return -1;
    }
    buzzer_start(buzzer);
    ros_sleep_ms(ms);
    return buzzer_stop(buzzer);
}
