/*
 * app_term.h - 应用层终端入口
 *
 * 结构与 apps/f103rc/app_term.h 一致：把一路 stream 包装成 terminal_t，
 * 在单独的 ROS 任务里跑 terminal_tick。
 *
 * 传输差异：f103rc 的控制台就是 UART1，传 hal_uart_t；
 * PC 的默认 stdio 是 pc_io（stdin/stdout），且 UART1 可能被网关/Modbus
 * 占用，因此这里直接接收 stream_t，io 为 NULL 时取平台默认 stdio。
 */

#ifndef APP_TERM_H
#define APP_TERM_H

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * app_term_init - 启动终端任务
 *
 * @io  终端输入/输出流；NULL 时使用 ros_io_platform_default()
 *
 * 做两件事：
 *   1. terminal_init(&s_term, io, io, "> ")（首次调用注册内建命令）
 *   2. ros_task_create(app_term_task, ...) 创建终端任务
 *
 * 终端任务用 terminal_tick 协作式驱动（ROS 轮询，每 1ms tick）。
 */
int app_term_init(stream_t *io);

/* 停止终端任务（设 running=false，等待任务自然退出） */
void app_term_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_TERM_H */
