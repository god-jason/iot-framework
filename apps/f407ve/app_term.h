/*
 * app_term.h - 应用层终端入口
 *
 * 终端只依赖 stream_t，不直接访问 UART：
 *   1) app_main 自行打开串口流（uart_stream_attach）；
 *   2) app_term_init(stream) 初始化终端；
 *   3) app_term_start() 创建终端任务。
 *
 * PC 平台约定：
 *   uart0（config.id = 0）映射到 stdin/stdout，作为 shell 控制台；
 *   uart1..uart5（id 1..5）为 TCP 模拟串口（65501..65505），供网关使用。
 */

#ifndef APP_TERM_H
#define APP_TERM_H

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * app_term_init - 初始化终端（不创建任务）
 *
 * @io  读写共用的字节流（通常为 uart0 的 uart_stream）
 *      生命周期由调用方管理，终端关闭时只解绑不释放。
 */
int app_term_init(stream_t *io);

/* app_term_start - 创建终端任务并进入命令循环 */
int app_term_start(void);

/* 停止终端任务（设 running=false，等待任务自然退出） */
void app_term_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_TERM_H */
