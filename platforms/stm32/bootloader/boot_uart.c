/*
 * boot_uart.c - Bootloader UART1 与毫秒时基（F1/F4 共用）
 *
 * 使用 HSI：F1 8MHz / F4 16MHz，UART1 115200 8N1（PA9/PA10）。
 * SysTick 每 1ms 递增，供收发超时与延时使用；不依赖 HAL / libc。
 */

#include "boot_uart.h"

#if defined(STM32F10X_LD) || defined(STM32F10X_MD) || \
    defined(STM32F10X_HD) || defined(STM32F10X_CL) || defined(STM32F10X_XL)
#include "stm32f10x.h"
#define BOOT_SYSCLK_HZ      8000000U
#define BOOT_UART_BRR       69U         /* 8MHz / 115200 ≈ 69.44 */
#elif defined(STM32F4xx) || defined(STM32F407xx)
#include "stm32f4xx.h"
#define BOOT_SYSCLK_HZ      16000000U
#define BOOT_UART_BRR       139U        /* 16MHz / 115200 ≈ 138.9 */
#endif

/* USART1 寄存器位（两系列布局一致，避免设备头宏差异） */
#define BOOT_USART_SR_RXNE  (1UL << 5)
#define BOOT_USART_SR_TC    (1UL << 6)
#define BOOT_USART_SR_TXE   (1UL << 7)
#define BOOT_USART_CR1_RE   (1UL << 2)
#define BOOT_USART_CR1_TE   (1UL << 3)
#define BOOT_USART_CR1_UE   (1UL << 13)

uint32_t SystemCoreClock = BOOT_SYSCLK_HZ;

static volatile uint32_t s_ms;

void SysTick_Handler(void)
{
    s_ms++;
}

void boot_delay_ms(uint32_t ms)
{
    uint32_t start = s_ms;

    while ((s_ms - start) < ms) {
    }
}

void boot_uart_init(void)
{
    (void)SysTick_Config(BOOT_SYSCLK_HZ / 1000U);

#if defined(STM32F10X_LD) || defined(STM32F10X_MD) || \
    defined(STM32F10X_HD) || defined(STM32F10X_CL) || defined(STM32F10X_XL)
    RCC->APB2ENR |= (1UL << 2) | (1UL << 14);       /* IOPAEN | USART1EN */

    /* PA9 -> 复用推挽 50MHz，PA10 -> 上拉输入 */
    GPIOA->CRH &= ~(0x0FUL << 4);
    GPIOA->CRH |= (0x0BUL << 4);
    GPIOA->CRH &= ~(0x0FUL << 8);
    GPIOA->CRH |= (0x08UL << 8);
    GPIOA->ODR |= (1UL << 10);
#else
    RCC->AHB1ENR |= RCC_AHB1ENR_GPIOAEN;
    RCC->APB2ENR |= RCC_APB2ENR_USART1EN;

    /* PA9/PA10 -> AF7 */
    GPIOA->MODER &= ~((3UL << 18) | (3UL << 20));
    GPIOA->MODER |= (2UL << 18) | (2UL << 20);
    GPIOA->AFR[1] &= ~((0xFUL << 4) | (0xFUL << 8));
    GPIOA->AFR[1] |= (7UL << 4) | (7UL << 8);
    GPIOA->PUPDR &= ~(3UL << 20);
    GPIOA->PUPDR |= (1UL << 20);                    /* PA10 上拉 */
#endif

    USART1->BRR = BOOT_UART_BRR;
    USART1->CR1 = BOOT_USART_CR1_RE | BOOT_USART_CR1_TE | BOOT_USART_CR1_UE;
}

int boot_uart_getc(uint32_t timeout_ms)
{
    uint32_t start = s_ms;

    for (;;) {
        if ((USART1->SR & BOOT_USART_SR_RXNE) != 0U) {
            return (int)(USART1->DR & 0xFFU);
        }
        if (timeout_ms != 0U && (s_ms - start) >= timeout_ms) {
            return -1;
        }
    }
}

void boot_uart_putc(uint8_t c)
{
    while ((USART1->SR & BOOT_USART_SR_TXE) == 0U) {
    }
    USART1->DR = c;
}

void boot_uart_flush(void)
{
    while ((USART1->SR & BOOT_USART_SR_TC) == 0U) {
    }
}

void boot_uart_puts(const char *s)
{
    while (*s != '\0') {
        boot_uart_putc((uint8_t)*s++);
    }
}

void boot_uart_put_hex32(uint32_t v)
{
    int shift;

    boot_uart_puts("0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        uint32_t d = (v >> (uint32_t)shift) & 0x0FU;

        boot_uart_putc((uint8_t)(d < 10U ? ('0' + d) : ('A' + d - 10U)));
    }
}

void boot_uart_put_dec(uint32_t v)
{
    char buf[10];
    uint32_t i = 0U;

    if (v == 0U) {
        boot_uart_putc('0');
        return;
    }
    while (v > 0U && i < sizeof(buf)) {
        buf[i++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (i > 0U) {
        boot_uart_putc((uint8_t)buf[--i]);
    }
}

bool boot_uart_wait_req(uint32_t ms)
{
    uint32_t start = s_ms;

    while ((s_ms - start) < ms) {
        int c = boot_uart_getc(ms - (s_ms - start));

        if (c < 0) {
            break;
        }
        if (c == 'R' || c == 'r') {
            return true;
        }
    }
    return false;
}

int boot_uart_read_u32(uint32_t timeout_ms, uint32_t *out)
{
    uint32_t v = 0U;
    uint32_t i;

    for (i = 0U; i < 4U; i++) {
        int c = boot_uart_getc(timeout_ms);

        if (c < 0) {
            return -1;
        }
        v |= (uint32_t)(uint8_t)c << (i * 8U);
    }
    *out = v;
    return 0;
}
