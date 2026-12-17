#ifndef APP_UART_H
#define APP_UART_H

/*
 * app_uart.h - 串口分配（温控器）
 *
 *   USART1（PA9/PA10）  ：115200，日志与终端
 *   USART3（PB10/PB11） ：115200，RS485 Modbus RTU 从站，方向脚 DE=PB2
 */

#include "hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化两路串口，并把日志输出指向控制台 */
void app_uart_init(void);

/* 控制台串口（日志 / 终端） */
hal_uart_t *app_uart_console(void);

/* RS485 串口（Modbus 从站使用，DE 由 hal_uart 收发时自动切换） */
hal_uart_t *app_uart_rs485(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_UART_H */
