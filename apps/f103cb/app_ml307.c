/*
 * app_ml307.c - STM32F103CBT6 的 ML307(4G) 模组初始化
 *
 * UART2(PA2/PA3) 连接 ML307R 模组。本文件只负责初始化：
 *   AT 引擎 -> 模组握手 -> PDP 激活 -> net 后端注册。
 * 不包含任何演示/测试命令，业务侧在初始化成功后直接使用 ml307/net 接口。
 */

#include "app_ml307.h"

#include "app_uart.h"
#include "ros.h"
#include "at.h"
#include "ml307.h"
#include "net.h"

#include <string.h>

#define ML307_RX_BUF_SIZE       64U     /* 与 USART2 环形缓冲同源，单次读取量 */
#define ML307_LINE_BUF_SIZE     224U

static bool s_ready;
static uint8_t s_rx_buf[ML307_RX_BUF_SIZE];
static char s_line_buf[ML307_LINE_BUF_SIZE];

int app_ml307_init(void)
{
    at_config_t cfg;

    if (s_ready) {
        return 0;
    }
    ros_puts("ml307: init uart2");
    memset(&cfg, 0, sizeof(cfg));
    cfg.uart = app_uart_ml307();
    cfg.rx_buffer = s_rx_buf;
    cfg.rx_buffer_size = (uint32_t)sizeof(s_rx_buf);
    cfg.line_buffer = s_line_buf;
    cfg.line_buffer_size = (uint32_t)sizeof(s_line_buf);
    cfg.default_timeout = 500U;
    cfg.default_retry = 0U;
    cfg.echo_enabled = 0U;
    if (ml307_init(&cfg) != 0) {
        ros_puts("ml307: init failed");
        return -1;
    }
    if (ml307_start() != 0) {
        ros_puts("ml307: no AT response");
        return -1;
    }
    ros_puts("ml307: ready");
    /* 激活 PDP；模组可能已激活而返回错误，忽略继续 */
    (void)ml307_network_connect(NULL);
    if (net_init() != NET_OK) {
        ros_puts("net: init failed");
        return -1;
    }
    s_ready = true;
    return 0;
}
