/*
 * boot_uart.h - Bootloader UART1 与毫秒时基（F1/F4 共用）
 *
 * Bootloader 使用 HSI（F1 8MHz / F4 16MHz），UART1 115200 8N1（PA9/PA10）；
 * SysTick 提供 1ms 计数，供收发超时与延时使用。
 * 不依赖 HAL / RTOS / libc。
 */

#ifndef BOOT_UART_H
#define BOOT_UART_H

#include <stdint.h>
#include <stdbool.h>

/* 初始化 SysTick(1ms) 与 USART1（PA9/PA10，115200） */
void boot_uart_init(void);

/* 基于 SysTick 的忙等延时 */
void boot_delay_ms(uint32_t ms);

/* 读取一个字节；超时返回 -1，timeout_ms=0 表示一直等待 */
int boot_uart_getc(uint32_t timeout_ms);

void boot_uart_putc(uint8_t c);
void boot_uart_flush(void);
void boot_uart_puts(const char *s);
void boot_uart_put_hex32(uint32_t v);
void boot_uart_put_dec(uint32_t v);

/* 在 ms 毫秒内等待串口升级请求字符 'R'/'r' */
bool boot_uart_wait_req(uint32_t ms);

/* 读取小端 u32；成功返回 0，超时返回 -1（每个字节独立超时） */
int boot_uart_read_u32(uint32_t timeout_ms, uint32_t *out);

#endif /* BOOT_UART_H */
