/*
 * uart_stream.h - 串口字节流（hal_uart 适配）
 *
 * 把 hal_uart 句柄包装成 stream_t：
 *   - 读：按 stream_read 传入的 timeout 等首个字节（0 = 只取接收环形
 *         缓冲里的数据），拿到后再把已就绪的字节尽力取满；
 *   - 写：hal_uart_transmit（阻塞到发完或超时）；
 *   - 关：仅当串口由本对象建立时才 hal_uart_deinit。
 *
 * 两种用法：
 *   1) uart_stream_open()   由本对象按配置初始化/反初始化串口；
 *   2) uart_stream_attach() 直接嵌入板级已有的 hal_uart_t（如控制台串口、
 *      board_shell_uart() 返回的句柄），close 只解绑。
 *
 * 说明：hal_uart 的接收依赖 1 字节中断环形缓冲（hal_uart_init 已启动），
 * 因此无需调用方再开 receive_it；读取线程与中断之间由 HAL 内部缓冲解耦。
 */

#ifndef UART_STREAM_H
#define UART_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "hal_uart.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t    base;         /* 必须是第一个成员（便于强转） */
    hal_uart_t *uart;         /* 指向的串口句柄（自有或外部嵌入） */
    hal_uart_t  owned;        /* uart_stream_open 时使用 */
    bool        owns;         /* close 时是否 hal_uart_deinit */
    uint32_t    timeout_ms;   /* 写超时（毫秒） */
    bool        opened;
} uart_stream_t;

/*
 * 按配置初始化串口并绑定；timeout_ms 为写超时。
 * 返回 0 成功；-1 参数非法或 hal_uart_init 失败。
 */
int  uart_stream_open(uart_stream_t *us, const hal_uart_config_t *cfg,
                      uint32_t timeout_ms);

/*
 * 直接嵌入一个已经初始化好的串口句柄：
 *   - 不接管所有权，uart_stream_close() 只解绑；
 *   - timeout_ms 为写超时。
 */
int  uart_stream_attach(uart_stream_t *us, hal_uart_t *uart,
                        uint32_t timeout_ms);

bool uart_stream_opened(const uart_stream_t *us);

/* 关闭（可重复调用）；外部嵌入的串口只解绑不反初始化 */
void uart_stream_close(uart_stream_t *us);

#ifdef __cplusplus
}
#endif

#endif /* UART_STREAM_H */
