/*
 * uart_stream.c - 串口字节流（hal_uart 适配）
 *
 * hal_uart_receive 的返回约定：只有收满 length 才返回 HAL_OK，否则返回
 * HAL_TIMEOUT（已收到的字节写在 data 里，但长度不可知）。因此这里：
 *   1) 先要 1 字节，用 timeout_ms 决定"是否阻塞等"；
 *   2) 再用 timeout=0 逐字节取缓冲里已有的数据，直到取空或满了 len。
 * 这样既不会丢掉部分数据，也不需要额外统计接收长度。
 */

#include "uart_stream.h"

#include "hal_def.h"
#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int us_read(stream_t *s, void *buf, uint32_t len)
{
    uart_stream_t *us = (uart_stream_t *)s;
    uint8_t *p = (uint8_t *)buf;
    int n;

    if (us == NULL || !us->opened || us->uart == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }

    /*
     * hal_uart_receive 现在是"一次尽可能多读"：
     *   等到首字节（最多等 us->timeout_ms，0 = 非阻塞），
     *   然后把接收缓冲里已就绪的数据取满即返回。
     * 返回 >0 字节数 / 0 本轮无数据 / <0 参数或状态错误。
     */
    n = hal_uart_receive(us->uart, p, (size_t)len, us->timeout_ms);
    if (n > 0) {
        return n;
    }
    return (n < 0) ? -1 : 0;                /* 0：本轮无数据 */
}

static int us_write(stream_t *s, const void *buf, uint32_t len)
{
    uart_stream_t *us = (uart_stream_t *)s;

    if (us == NULL || !us->opened || us->uart == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    if (hal_uart_transmit(us->uart, (const uint8_t *)buf, (size_t)len,
                          us->timeout_ms) != HAL_OK) {
        return -1;
    }
    return (int)len;
}

static int us_close_cb(stream_t *s)
{
    uart_stream_close((uart_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

/* 运行时调整读超时：RTU 判帧时可在"响应超时"与"3.5T 帧间隔"之间切换 */
static int us_set_timeout(stream_t *s, uint32_t timeout_ms)
{
    uart_stream_t *us = (uart_stream_t *)s;

    if (us == NULL) {
        return -1;
    }
    uart_stream_set_timeout(us, timeout_ms);
    return 0;
}

static void uart_bind(uart_stream_t *us, hal_uart_t *uart, uint32_t timeout_ms,
                      bool owns)
{
    us->uart = uart;
    us->owns = owns;
    us->timeout_ms = timeout_ms;
    us->opened = true;
    us->base.read = us_read;
    us->base.write = us_write;
    us->base.close = us_close_cb;
    us->base.user = us;
    us->base.set_timeout = us_set_timeout;
}

int uart_stream_open(uart_stream_t *us, const hal_uart_config_t *cfg,
                     uint32_t timeout_ms)
{
    if (us == NULL || cfg == NULL) {
        return -1;
    }
    memset(us, 0, sizeof(*us));
    if (hal_uart_init(&us->owned, cfg) != HAL_OK) {
        return -1;
    }
    uart_bind(us, &us->owned, timeout_ms, true);
    return 0;
}

int uart_stream_attach(uart_stream_t *us, hal_uart_t *uart, uint32_t timeout_ms)
{
    if (us == NULL || uart == NULL) {
        return -1;
    }
    memset(us, 0, sizeof(*us));
    uart_bind(us, uart, timeout_ms, false);  /* 不接管所有权 */
    return 0;
}

void uart_stream_set_timeout(uart_stream_t *us, uint32_t timeout_ms)
{
    if (us != NULL) {
        us->timeout_ms = timeout_ms;
    }
}

bool uart_stream_opened(const uart_stream_t *us)
{
    return (us != NULL) && us->opened;
}

void uart_stream_close(uart_stream_t *us)
{
    if (us == NULL || !us->opened) {
        return;
    }
    if (us->owns && us->uart != NULL) {
        (void)hal_uart_deinit(us->uart);
    }
    us->uart = NULL;
    us->opened = false;
    us->owns = false;
}

stream_t *uart_stream_io(uart_stream_t *us)
{
    return (us != NULL) ? &us->base : NULL;
}
