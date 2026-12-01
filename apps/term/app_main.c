/*
 * apps/term/app_main.c - PC terminal 交互示例
 *
 * 由 platforms/pc/pc_main.c 创建为独立任务。流程：
 *   1. 初始化 PC 平台 UART1（instance 0 → stdin/stdout）
 *   2. uart_stream_attach 把 UART1 包成 stream_t
 *   3. terminal_init + terminal_tick 循环跑交互式命令行
 *
 * 交互示例（xmake r app-term）：
 *   > help                 列出内置命令
 *   > echo hello           一次性命令
 *   > sleep 3000           异步任务：占 job 1，3 秒后结束
 *   > bg sleep 5000        再起一个异步任务：job 2
 *   > jobs                 查看正在跑的异步任务
 *   > pause 1              暂停 job 1（sleep 计时停住）
 *   > resume 1             恢复 job 1（继续走剩余时间）
 *   > kill 2               停止 job 2
 *   > ps                   查看 ROS 任务
 *   > exit                 退出
 *
 * 说明：ROS_PC_REAL_TIME 让 1 tick ≈ 1ms 真实时间，所以 sleep 3 秒就是 3 秒。
 */

#include "ros.h"
#include "app.h"
#include "hal_uart.h"
#include "uart_stream.h"
#include "terminal.h"
#include "version.h"

#include <string.h>

static hal_uart_t   s_uart;
static uart_stream_t s_us;
static terminal_t   s_term;

void app_main(void *arg)
{
    (void)arg;

    version_print();

    /* PC 平台 UART1（instance 0）：发送到 stdout，接收非阻塞读 stdin */
    {
        hal_uart_config_t cfg;

        memset(&cfg, 0, sizeof(cfg));
        cfg.baudrate    = 115200U;
        cfg.word_length = HAL_UART_WORD_8BIT;
        cfg.parity      = HAL_UART_PARITY_NONE;
        cfg.stop_bits   = HAL_UART_STOP_1;
        cfg.flow_control= HAL_UART_FLOW_NONE;
        cfg.mode        = HAL_UART_MODE_TX_RX;
        cfg.id          = 0U;              /* 0 = UART1 → stdin/stdout */
        (void)hal_uart_init(&s_uart, &cfg);
    }

    if (uart_stream_attach(&s_us, &s_uart, 0U) != 0) {
        ros_puts("term: uart attach failed\n");
        app_set_exit_code(1);
        return;
    }

    ros_puts("term: ready (type 'help' for commands, 'exit' to quit)\r\n");

    if (terminal_init(&s_term, (stream_t *)&s_us, (stream_t *)&s_us,
                      "> ") != 0) {
        ros_puts("term: init failed\n");
        app_set_exit_code(1);
        return;
    }

    while (terminal_tick(&s_term)) {   /* 阻塞交互直到 exit / EOF */
        ros_sleep_ms(1U);
    }

    uart_stream_close(&s_us);
    ros_stop();
}
