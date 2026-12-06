/*
 * app_term.h - F103CB 应用层终端入口
 *
 * 把 UART1（app_uart_console）包装成 terminal_t，
 * 在单独的 ROS 任务里跑 terminal_tick。
 *
 * 与 Modbus RTU 共用 UART1 的说明：
 *   UART1 初始化 9600 8N1，Modbus RTU 从站通过 HAL 内部的接收中断环
 *   形缓冲工作；终端也需要读同一缓冲。两者用不同接口：
 *     - Modbus：hal_uart_read_ex（按 Modbus 帧时序读）
 *     - Terminal：uart_stream_t → stream_gets（按行缓冲读）
 *   在 F103CB 精简固件里，终端任务常驻、Modbus 同时跑；
 *   两者都从 hal_uart 的同一个 1 字节中断环形缓冲取数据，
 *   需要在 hal_uart_read_ex / hal_uart_read 的互斥上加保护。
 *   （当前 HAL 实现可能已内部解决，若有帧丢失再补互斥）。
 */

#ifndef APP_TERM_H
#define APP_TERM_H

#include "hal_uart.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * app_term_init - 启动终端任务
 *
 * @uart  UART1 句柄（app_uart_console() 返回值，已初始化 9600 8N1）
 *
 * 做三件事：
 *   1. uart_stream_attach(&s_term_stream, uart, 3000) 把 UART1 嵌成 stream
 *      （3000 为写超时；读由 terminal_tick 传 0，只取缓存不阻塞）
 *   2. terminal_init(&s_term, (stream_t *)&s_term_stream,
 *                    (stream_t *)&s_term_stream, "> ")
 *   3. ros_task_create(app_term_task, ...) 创建终端任务
 *
 * 终端任务用 terminal_tick 协作式驱动（ROS 轮询，每 1ms tick）。
 */
int app_term_init(hal_uart_t *uart);

/* 停止终端任务（设 running=false，等待任务自然退出） */
void app_term_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_TERM_H */
