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

/* SysTick 中断：每 1ms 递增毫秒计数。
 * 无参、无返回值；由 SysTick_Config 配置为 1kHz 触发。
 * 中断上下文仅做自增，保持执行极短，供延时与超时使用。 */
void SysTick_Handler(void)
{
    s_ms++;
}

/* 阻塞延时 ms 毫秒。
 * 依赖 SysTick 每毫秒递增的 s_ms，用无符号差值比较，可自然跨越 32 位回绕。
 * 忙等实现、不进入低功耗，仅用于 bootloader 启动阶段。 */
void boot_delay_ms(uint32_t ms)
{
    uint32_t start = s_ms;

    while ((s_ms - start) < ms) {
    }
}

/* 初始化 USART1 为 115200 8N1，并配置 PA9/PA10。
 * 前提：系统运行在 HSI（F1 8MHz / F4 16MHz），BRR 已按此预先算好。
 * 使能 GPIO 与 USART1 时钟；PA9 复用推挽输出，PA10 上拉输入接收。
 * 无返回值；配置错误不会在此报告。 */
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

/* 从 USART1 阻塞读取 1 字节。
 * timeout_ms 为 0 表示一直等待；否则超时返回 -1。
 * 轮询 RXNE，读 DR 低 8 位；超时基于 s_ms 的毫秒计数。 */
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

/* 阻塞发送 1 字节。
 * 先等待 TXE（发送数据寄存器空）再写 DR；不等待移位完成，必要时配合 flush。 */
void boot_uart_putc(uint8_t c)
{
    while ((USART1->SR & BOOT_USART_SR_TXE) == 0U) {
    }
    USART1->DR = c;
}

/* 等待发送移位完成（TC 置位）。
 * 用于复位或切换波特率前，确保最后一个字节已真正从引脚发出。 */
void boot_uart_flush(void)
{
    while ((USART1->SR & BOOT_USART_SR_TC) == 0U) {
    }
}

/* 发送以 '\0' 结尾的字符串，逐字节阻塞输出。
 * 不发送结尾 '\0'；指针非空由调用者保证。 */
void boot_uart_puts(const char *s)
{
    while (*s != '\0') {
        boot_uart_putc((uint8_t)*s++);
    }
}

/* 以 "0x" + 8 位大写十六进制打印 32 位整数。
 * 从最高半字节到最低半字节依次输出，固定 8 位、含前导零。 */
void boot_uart_put_hex32(uint32_t v)
{
    int shift;

    boot_uart_puts("0x");
    for (shift = 28; shift >= 0; shift -= 4) {
        uint32_t d = (v >> (uint32_t)shift) & 0x0FU;

        boot_uart_putc((uint8_t)(d < 10U ? ('0' + d) : ('A' + d - 10U)));
    }
}

/* 以十进制打印无符号 32 位整数（无前导零）。
 * 栈上 buf 最多 10 位，倒序生成后正序输出；0 直接输出 '0'。 */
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

/* 在 ms 毫秒内等待收到 'R'/'r' 请求字符。
 * 命中返回 true，超时返回 false；每次按剩余时间调用 getc，避免总超时被拉长。 */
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

/* 读取 4 字节并按小端拼成 32 位值写入 *out。
 * 成功返回 0，任一字节超时返回 -1；每次 getc 均以 timeout_ms 作为字节超时。 */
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
