/*
 * hal_exti.c - STM32F1 EXTI 寄存器实现（不依赖 Cube HAL）
 *
 * 通过 AFIO->EXTICR 选择端口，EXTI 配置边沿触发并注册回调。
 * 共用中断入口：EXTI0~4 独立入口，EXTI5~9 与 EXTI10~15 共用入口。
 */

#if defined(ROS_STM32_F1)

#include "hal.h"
#include "stm32f10x.h"

#define STM32_RCC_APB2ENR_AFIOEN   (1UL << 0)
#define STM32_RCC_APB2ENR_IOPAEN   (1UL << 2)

typedef struct {
    bool used;
    uint16_t pin;
    hal_exti_callback_t callback;
    void *user_data;
} stm32_exti_slot_t;

static stm32_exti_slot_t s_stm32_exti[16];

/* 选择 EXTI 线 index 对应的 GPIO 端口（写 AFIO->EXTICR）。
 * EXTICR 每 4 条线一组、每条占 4 位；port 0..6 对应 PA..PG。 */
static void stm32_exti_port_select(uint32_t index, uint32_t port)
{
    uint32_t reg = index / 4U;
    uint32_t shift = (index % 4U) * 4U;

    AFIO->EXTICR[reg] = (AFIO->EXTICR[reg] & ~(0x0FUL << shift)) |
                        ((port & 0x0FUL) << shift);
}

/* 由 EXTI 线号映射到 NVIC 中断号。
 * 0..4 各自独立入口，5..9 共用 EXTI9_5，10..15 共用 EXTI15_10。 */
static IRQn_Type stm32_exti_irqn(uint32_t index)
{
    if (index <= 4U) {
        return (IRQn_Type)(EXTI0_IRQn + (int32_t)index);
    }
    if (index <= 9U) {
        return EXTI9_5_IRQn;
    }
    return EXTI15_10_IRQn;
}

/* 初始化一路 EXTI 外部中断。
 * 参数 pin：HAL 引脚编码（含端口与线号）；config：触发边沿、回调、优先级。
 * 前提：内部会自动开启 AFIO 与对应 GPIO 端口时钟。
 * 步骤：GPIO 配输入 -> 清 EXTI 使能/边沿 -> 设 RTSR/FTSR -> 选端口 ->
 * 清挂起 -> 记录回调 -> 设 NVIC 优先级并开中断。
 * 返回 HAL_OK/HAL_INVALID_PARAM。 */
int hal_exti_init(uint16_t pin, const hal_exti_config_t *config)
{
    hal_gpio_config_t gpio;
    uint32_t index = HAL_PIN_GET_INDEX(pin);
    uint32_t port = HAL_PIN_GET_PORT(pin);
    uint32_t mask;

    if (config == NULL || index > 15U || port > 6U) {
        return HAL_INVALID_PARAM;
    }

    /* AFIO 与对应 GPIO 端口时钟 */
    RCC->APB2ENR |= STM32_RCC_APB2ENR_AFIOEN | (STM32_RCC_APB2ENR_IOPAEN << port);

    /* 输入模式，触发边沿由 EXTI 配置 */
    gpio.mode = HAL_GPIO_MODE_INPUT;
    gpio.output = HAL_GPIO_OUTPUT_PP;
    gpio.pull = HAL_GPIO_NOPULL;
    gpio.speed = HAL_GPIO_SPEED_LOW;
    gpio.alternate = 0U;
    gpio.initial_level = HAL_GPIO_LOW;
    if (hal_gpio_init(pin, &gpio) != HAL_OK) {
        return HAL_INVALID_PARAM;
    }

    mask = 1UL << index;
    EXTI->IMR &= ~mask;
    EXTI->EMR &= ~mask;
    EXTI->RTSR &= ~mask;
    EXTI->FTSR &= ~mask;

    switch (config->trigger) {
    case HAL_EXTI_RISING:
        EXTI->RTSR |= mask;
        break;
    case HAL_EXTI_FALLING:
        EXTI->FTSR |= mask;
        break;
    case HAL_EXTI_BOTH:
        EXTI->RTSR |= mask;
        EXTI->FTSR |= mask;
        break;
    default:
        return HAL_INVALID_PARAM;
    }

    stm32_exti_port_select(index, port);
    EXTI->PR = mask;

    s_stm32_exti[index].used = true;
    s_stm32_exti[index].pin = pin;
    s_stm32_exti[index].callback = config->callback;
    s_stm32_exti[index].user_data = config->user_data;

    NVIC_SetPriority(stm32_exti_irqn(index), config->priority);
    NVIC_EnableIRQ(stm32_exti_irqn(index));
    return HAL_OK;
}

/* 使能已初始化 EXTI 线的中断（置 IMR 并使能 NVIC）。
 * 未初始化或线号非法返回 HAL_NOT_READY。 */
int hal_exti_enable(uint16_t pin)
{
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if (index > 15U || !s_stm32_exti[index].used) {
        return HAL_NOT_READY;
    }
    EXTI->IMR |= (1UL << index);
    NVIC_EnableIRQ(stm32_exti_irqn(index));
    return HAL_OK;
}

/* 关闭 EXTI 线中断（清 IMR 并禁用 NVIC），保留线号与端口配置。
 * 线号非法返回 HAL_INVALID_PARAM。 */
int hal_exti_disable(uint16_t pin)
{
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if (index > 15U) {
        return HAL_INVALID_PARAM;
    }
    EXTI->IMR &= ~(1UL << index);
    NVIC_DisableIRQ(stm32_exti_irqn(index));
    return HAL_OK;
}

/* 清除 EXTI 挂起标志与 NVIC 挂起，用于中断处理前后消除误触发。
 * 线号非法返回 HAL_INVALID_PARAM。 */
int hal_exti_clear(uint16_t pin)
{
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if (index > 15U) {
        return HAL_INVALID_PARAM;
    }
    EXTI->PR = (1UL << index);
    NVIC_ClearPendingIRQ(stm32_exti_irqn(index));
    return HAL_OK;
}

/* 反初始化 EXTI 线：关中断、清挂起、端口选择归零并清除回调。
 * 线号非法返回 HAL_INVALID_PARAM。 */
int hal_exti_deinit(uint16_t pin)
{
    uint32_t index = HAL_PIN_GET_INDEX(pin);

    if (index > 15U) {
        return HAL_INVALID_PARAM;
    }
    (void)hal_exti_disable(pin);
    EXTI->PR = (1UL << index);
    stm32_exti_port_select(index, 0U);
    s_stm32_exti[index].used = false;
    s_stm32_exti[index].callback = NULL;
    s_stm32_exti[index].user_data = NULL;
    return HAL_OK;
}

/* 公共中断派发：扫描 [first,last] 线，逐条写 1 清 PR 并调用已注册回调。
 * 在中断上下文执行；回调参数为原始 pin 与 user_data。 */
static void stm32_exti_dispatch(uint32_t first, uint32_t last)
{
    uint32_t pending = EXTI->PR;
    uint32_t i;

    for (i = first; i <= last; i++) {
        uint32_t mask = 1UL << i;

        if ((pending & mask) == 0U) {
            continue;
        }
        EXTI->PR = mask;
        if (s_stm32_exti[i].used && (s_stm32_exti[i].callback != NULL)) {
            s_stm32_exti[i].callback(s_stm32_exti[i].pin,
                                     s_stm32_exti[i].user_data);
        }
    }
}

/* EXTI0 中断入口：派发线 0。 */
void EXTI0_IRQHandler(void)
{
    stm32_exti_dispatch(0U, 0U);
}

/* EXTI1 中断入口：派发线 1。 */
void EXTI1_IRQHandler(void)
{
    stm32_exti_dispatch(1U, 1U);
}

/* EXTI2 中断入口：派发线 2。 */
void EXTI2_IRQHandler(void)
{
    stm32_exti_dispatch(2U, 2U);
}

/* EXTI3 中断入口：派发线 3。 */
void EXTI3_IRQHandler(void)
{
    stm32_exti_dispatch(3U, 3U);
}

/* EXTI4 中断入口：派发线 4。 */
void EXTI4_IRQHandler(void)
{
    stm32_exti_dispatch(4U, 4U);
}

/* EXTI9_5 中断入口：派发线 5..9。 */
void EXTI9_5_IRQHandler(void)
{
    stm32_exti_dispatch(5U, 9U);
}

/* EXTI15_10 中断入口：派发线 10..15。 */
void EXTI15_10_IRQHandler(void)
{
    stm32_exti_dispatch(10U, 15U);
}

#endif /* ROS_STM32_F1 */
