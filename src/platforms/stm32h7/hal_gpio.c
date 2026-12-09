/*
 * hal_gpio.c - STM32H7 GPIO / PIN HAL 适配（HAL2 骨架）
 *
 * 与 F4 的 GPIO 模型一致：用户提供 HAL 句柄，中断由用户 IRQHandler 转发。
 * H7 的 GPIO 寄存器与 API 与 F4 基本一致，因此这里的实现可直接用于 HAL2。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 把公共速度档映射为 GPIO_SPEED_FREQ_x。
 * 速度决定输出驱动级的翻转沿斜率：档位越高边沿越陡、可用频率越高，但
 * EMI 与过冲也越大。H7 的 VERY_HIGH 仅建议用于 SPI/SDMMC 等高速信号。 */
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

/* 把公共上下拉枚举映射为 GPIO_PULLUP/PULLDOWN/NOPULL。
 * 输入悬空时建议上拉或下拉，否则高阻引脚易受噪声影响并增加漏电。 */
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

/* 初始化单个引脚：解析端口/引脚号，按模式配置输入、输出、模拟或复用功能。
 * pin 为框架编码（端口号 + 0..15 引脚号），每端口只有 16 个引脚。
 * 输出模式先写 ODR 再切模式，避免使能输出瞬间出现错误的初始电平毛刺。
 * 模拟模式强制 NOPULL：上下拉会与外部模拟网络形成分压，破坏采样精度。
 * 复用模式需给出正确的 AF 编号，否则信号不会接到外设。
 * 前提：对应 GPIO 端口时钟已使能（HAL_GPIO_Init 不会自动开时钟）。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 复位引脚到模拟高阻态（HAL_GPIO_DeInit 的默认复位值），释放对引脚的占用。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 设置引脚输出电平。底层走 BSRR 置位/复位寄存器，是单次写操作，
 * 不会读改写 ODR，因此多任务/中断并发写同一端口的不同引脚也不会互相丢失。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 读取引脚电平（IDR 输入数据寄存器）。
 * 输出模式下读回的是引脚真实电平，若被外部强拉会与 ODR 不一致，可据此
 * 判断短路/冲突；模拟模式下该读数无意义。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 翻转引脚电平（HAL_GPIO_TogglePin 内部读 ODR 后写 BSRR）。
 * 注意“读-改-写”两步之间有窗口，若同一引脚被中断同时翻转，可能丢失一次翻转。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 置高电平，等价于 hal_gpio_write(pin, HAL_GPIO_HIGH)。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_gpio_set(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_HIGH);
}

/* 置低电平，等价于 hal_gpio_write(pin, HAL_GPIO_LOW)。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_gpio_reset(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_LOW);
}

/* 按“引脚功能”而非“电气模式”初始化引脚，供外设驱动统一入口使用。
 * GPIO 功能按输入处理（方向由外部/驱动决定）；AF 固定推挽、高速、无上下拉；
 * 模拟功能用于 ADC/DAC 引脚。此路径不设置初始输出电平，也不支持开漏，
 * 需要精确电气配置时请改用 hal_gpio_init()。
 * 前提：端口时钟已使能。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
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

/* 复位引脚，等同于 hal_gpio_deinit()。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_pin_deinit(uint16_t pin)
{
    return hal_gpio_deinit(pin);
}

#endif /* ROS_STM32_H7 */
