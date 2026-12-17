#ifndef APP_UART_H
#define APP_UART_H

/*
 * app_uart.h - 串口分配（温控器）
 *
 *   USART1（PA9/PA10） ：日志与终端
 *   USART2（PA2/PA3）  ：ML307 4G 模组；模组复位脚 PA11
 *   UART4（PC10/PC11） ：RS485-1，方向脚 DE = PA1
 *   USART3（PB10/PB11）：RS485-2，方向脚 DE = PB2（Modbus RTU 从站）
 */

#include "hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化串口、模组复位脚，并把日志输出指向控制台 */
void app_uart_init(void);

hal_uart_t *app_uart_console(void);
hal_uart_t *app_uart_ml307(void);
hal_uart_t *app_uart_rs485_1(void);
hal_uart_t *app_uart_rs485_2(void);

/* ML307 复位脚：assert=true 拉低复位 */
void app_uart_ml307_reset(bool assert);

/* 按配置重设两路 RS485 的波特率/校验（parity：0 无 / 1 偶 / 2 奇） */
int app_uart_reconfigure(uint32_t baudrate, uint8_t parity);

/* 波特率档位表：菜单 bd 选项 0..5 */
#define APP_UART_BAUD_COUNT     6U
uint32_t app_uart_baud_at(uint8_t index);
uint8_t  app_uart_baud_index(uint32_t baudrate);

#ifdef __cplusplus
}
#endif

#endif /* APP_UART_H */
