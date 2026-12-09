/*
 * hal_gpio.c - STM32F4 GPIO / PIN HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/*
 * 把平台速度枚举映射为 GPIO_SPEED_FREQ_x。
 * 说明：速度仅影响输出边沿的驱动能力/EMI，不改变逻辑电平；
 *       低速可降低噪声和功耗，高速用于 SPI/SDIO 等快速信号。
 */
static uint32_t stm32_gpio_speed(hal_gpio_speed_e speed)
{
    switch (speed) {
    case HAL_GPIO_SPEED_LOW:
        return GPIO_SPEED_FREQ_LOW;
    case HAL_GPIO_SPEED_MEDIUM:
        return GPIO_SPEED_FREQ_MEDIUM;
    case HAL_GPIO_SPEED_HIGH:
        return GPIO_SPEED_FREQ_HIGH;
    case HAL_GPIO_SPEED_VERY_HIGH:
        return GPIO_SPEED_FREQ_VERY_HIGH;
    default:
        return GPIO_SPEED_FREQ_LOW;
    }
}

/*
 * 把上下拉枚举映射为 GPIO_PULLUP/PULLDOWN/NOPULL。
 * 说明：输入浮空时电平不确定，按键/开漏总线应显式配置上拉。
 */
static uint32_t stm32_gpio_pull(hal_gpio_pull_e pull)
{
    switch (pull) {
    case HAL_GPIO_PULLUP:
        return GPIO_PULLUP;
    case HAL_GPIO_PULLDOWN:
        return GPIO_PULLDOWN;
    case HAL_GPIO_NOPULL:
    default:
        return GPIO_NOPULL;
    }
}

/*
 * 按功能模式初始化一个引脚。
 * 参数：pin 为“端口号<<8 | 引脚号”的编码，引脚号必须 <= 15；
 *       config 描述模式（输入/推挽输出/开漏输出/模拟/复用）。
 * 返回：HAL_OK；端口非法或模式未知返回 HAL_INVALID_PARAM。
 * 说明：输出模式先写 ODR 再切换方向，避免初始化瞬间出现毛刺；
 *       模拟模式强制 NOPULL，否则上下拉会直接拉偏 ADC 采样值；
 *       复用模式需给出正确的 alternate 编号（对应 AF0..AF15）。
 */
int hal_gpio_init(uint16_t pin, const hal_gpio_config_t *config)
{
    GPIO_InitTypeDef init;
    GPIO_TypeDef *port;
    uint32_t index;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }

    port = stm32_gpio_port(HAL_PIN_GET_PORT(pin));
    index = HAL_PIN_GET_INDEX(pin);
    if ((port == NULL) || (index > 15U)) {
        return HAL_INVALID_PARAM;
    }

    memset(&init, 0, sizeof(init));
    init.Pin = stm32_pin_mask(index);
    init.Pull = stm32_gpio_pull(config->pull);
    init.Speed = stm32_gpio_speed(config->speed);

    switch (config->mode) {
    case HAL_GPIO_MODE_INPUT:
        init.Mode = GPIO_MODE_INPUT;
        break;
    case HAL_GPIO_MODE_OUTPUT:
        init.Mode = (config->output == HAL_GPIO_OUTPUT_OD) ?
                    GPIO_MODE_OUTPUT_OD : GPIO_MODE_OUTPUT_PP;
        HAL_GPIO_WritePin(port, init.Pin,
                          (config->initial_level == HAL_GPIO_HIGH) ?
                          GPIO_PIN_SET : GPIO_PIN_RESET);
        break;
    case HAL_GPIO_MODE_ANALOG:
        init.Mode = GPIO_MODE_ANALOG;
        init.Pull = GPIO_NOPULL;
        break;
    case HAL_GPIO_MODE_AF:
        init.Mode = (config->output == HAL_GPIO_OUTPUT_OD) ?
                    GPIO_MODE_AF_OD : GPIO_MODE_AF_PP;
        init.Alternate = config->alternate;
        break;
    default:
        return HAL_INVALID_PARAM;
    }

    HAL_GPIO_Init(port, &init);
    return HAL_OK;
}

/*
 * 把引脚恢复为复位默认状态（输入浮空）。
 * 返回：HAL_OK；端口非法返回 HAL_INVALID_PARAM。
 * 注意：若引脚正被外设复用，应先关闭该外设再调用。
 */
int hal_gpio_deinit(uint16_t pin)
{
    GPIO_TypeDef *port = stm32_gpio_port(HAL_PIN_GET_PORT(pin));
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if ((port == NULL) || (index > 15U)) {
        return HAL_INVALID_PARAM;
    }
    HAL_GPIO_DeInit(port, stm32_pin_mask(index));
    return HAL_OK;
}

/*
 * 写引脚电平（写 BSRR，单周期且不会被读改写打断）。
 * 返回：HAL_OK；端口非法返回 HAL_INVALID_PARAM。
 * 说明：开漏输出写高仅为高阻，需外部上拉才能得到高电平。
 */
int hal_gpio_write(uint16_t pin, hal_gpio_level_e level)
{
    GPIO_TypeDef *port = stm32_gpio_port(HAL_PIN_GET_PORT(pin));
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if ((port == NULL) || (index > 15U)) {
        return HAL_INVALID_PARAM;
    }
    HAL_GPIO_WritePin(port, stm32_pin_mask(index),
                      (level == HAL_GPIO_HIGH) ? GPIO_PIN_SET : GPIO_PIN_RESET);
    return HAL_OK;
}

/*
 * 读引脚实际电平（读 IDR，反映引脚上的真实电压而非输出锁存值）。
 * 返回：HAL_OK；端口非法或 level 为空返回 HAL_INVALID_PARAM。
 */
int hal_gpio_read(uint16_t pin, hal_gpio_level_e *level)
{
    GPIO_TypeDef *port = stm32_gpio_port(HAL_PIN_GET_PORT(pin));
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if ((port == NULL) || (index > 15U) || (level == NULL)) {
        return HAL_INVALID_PARAM;
    }
    *level = (HAL_GPIO_ReadPin(port, stm32_pin_mask(index)) == GPIO_PIN_SET) ?
             HAL_GPIO_HIGH : HAL_GPIO_LOW;
    return HAL_OK;
}

/*
 * 翻转引脚输出电平。
 * 返回：HAL_OK；端口非法返回 HAL_INVALID_PARAM。
 * 说明：Cube 通过读 ODR 再写实现，非原子操作；中断中并发翻转同一引脚需自行保护。
 */
int hal_gpio_toggle(uint16_t pin)
{
    GPIO_TypeDef *port = stm32_gpio_port(HAL_PIN_GET_PORT(pin));
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if ((port == NULL) || (index > 15U)) {
        return HAL_INVALID_PARAM;
    }
    HAL_GPIO_TogglePin(port, stm32_pin_mask(index));
    return HAL_OK;
}

/*
 * 输出高电平（hal_gpio_write 的语法糖）。
 * 返回：同 hal_gpio_write。
 */
int hal_gpio_set(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_HIGH);
}

/*
 * 输出低电平（hal_gpio_write 的语法糖）。
 * 返回：同 hal_gpio_write。
 */
int hal_gpio_reset(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_LOW);
}

/*
 * 按“GPIO/AF/模拟”三种用途的简化配置初始化引脚。
 * 参数：config->function 选择用途；AF 时 config->alternate 为复用编号。
 * 返回：HAL_OK；引脚非法或用途未知返回 HAL_INVALID_PARAM。
 * 说明：这里固定 NOPULL + 高速，适合 SPI/I2C 等外设信号；
 *       需要上下拉时应改用 hal_gpio_init。
 *       纯 GPIO 用途仅配成输入，输出请用 hal_gpio_init 指定方向与初值。
 */
int hal_pin_init(const hal_pin_config_t *config)
{
    GPIO_InitTypeDef init;
    GPIO_TypeDef *port;
    uint32_t index;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }

    port = stm32_gpio_port(HAL_PIN_GET_PORT(config->pin));
    index = HAL_PIN_GET_INDEX(config->pin);
    if ((port == NULL) || (index > 15U)) {
        return HAL_INVALID_PARAM;
    }

    memset(&init, 0, sizeof(init));
    init.Pin = stm32_pin_mask(index);
    init.Pull = GPIO_NOPULL;
    init.Speed = GPIO_SPEED_FREQ_HIGH;

    switch (config->function) {
    case HAL_PIN_FUNCTION_GPIO:
        init.Mode = GPIO_MODE_INPUT;
        break;
    case HAL_PIN_FUNCTION_AF:
        init.Mode = GPIO_MODE_AF_PP;
        init.Alternate = config->alternate;
        break;
    case HAL_PIN_FUNCTION_ANALOG:
        init.Mode = GPIO_MODE_ANALOG;
        break;
    default:
        return HAL_INVALID_PARAM;
    }

    HAL_GPIO_Init(port, &init);
    return HAL_OK;
}

/*
 * 复用引脚反初始化，等价于 hal_gpio_deinit。
 * 返回：同 hal_gpio_deinit。
 */
int hal_pin_deinit(uint16_t pin)
{
    return hal_gpio_deinit(pin);
}


#endif /* ROS_STM32_F4 */
