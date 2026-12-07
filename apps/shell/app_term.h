/*
 * app_term.h - 应用层终端入口
 *
 * 与 apps/f103rc/app_term.h 一致：把 UART 包装成 terminal_t，
 * 在单独的 ROS 任务里跑 terminal_tick。
 *
 * PC 平台约定：
 *   uart0（config.id = 0）映射到 stdin/stdout，作为 shell 控制台；
 *   uart1..uart5（id 1..5）为 TCP 模拟串口（65501..65505），供网关使用。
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
 * @uart  已初始化的 UART 句柄（shell 传入 uart0）
 *
 * 做三件事：
 *   1. uart_stream_attach(&s_term_stream, uart, 3000) 把 UART 嵌成 stream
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
