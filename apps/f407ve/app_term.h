/*
 * app_term.h - F407VE 应用层终端入口
 *
 * 把 UART1（board_uart1 / board_shell_uart）包装成 terminal_t，
 * 在单独的 ROS 任务里跑 terminal_tick。
 *
 * UART1（PA9 TX / PA10 RX）默认 115200 8N1，同时用于 trace、终端与 printf。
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
 * @uart 已初始化的 UART1 句柄（board_uart1() 返回值）
 *
 * 做三件事：
 *   1. uart_stream_attach(&s_term_stream, uart, 3000) 把 UART1 嵌成 stream
 *      （3000 为写超时；读由 terminal_tick 传 0，只取缓存不阻塞）
 *   2. terminal_init(&s_term, ..., "> ") 注册内建命令
 *   3. ros_task_create(app_term_task, ...) 创建终端任务
 *
 * 返回 0 成功；-1 参数/attach/init 失败；-2 任务创建失败。
 */
int app_term_init(hal_uart_t *uart);

/* 请求终端任务退出（设 running=false 并 terminal_stop） */
void app_term_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_TERM_H */
