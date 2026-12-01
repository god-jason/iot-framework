/*
 * app_term.c - F407VE UART1 终端接入
 *
 * 流程：
 *   board_trace_start() 已初始化 UART1 115200 8N1
 *   app_term_init(board_uart1())
 *     ├─ uart_stream_attach 把已初始化的 UART1 嵌成 stream（不接管所有权）
 *     ├─ terminal_init(&term, in, out, "> ")
 *     └─ ros_task_create(app_term_task, "term", ..., 2048, 5)
 *
 *   app_term_task
 *     └─ while (running) { terminal_tick(&term); ros_sleep_ms(1); }
 *        terminal_tick 内部驱动持续命令、非阻塞读 UART 缓存并按行执行。
 *
 * 与 roshell 的关系：本固件改用 src/command 的极简终端，不再启动 roshell
 * 会话（plat-board-f407ve 已不编译 stm32_shell.c）。
 */

#include "app_term.h"

#include "terminal.h"
#include "uart_stream.h"
#include "ros.h"

#include <string.h>

static uart_stream_t  s_term_stream;
static terminal_t     s_term;
static ros_task_t     s_term_task;
static bool           s_inited;
static volatile bool  s_term_running;

/* 终端任务栈：gateway/ml307/master 等命令在任务上下文里跑（含 JSON/协议栈），
 * 2KB 在 `gw start` 时会栈溢出，这里给 4KB */
#define APP_TERM_STACK_SIZE    4096U
/* 优先级：低于 app 主任务（6），避免抢占设备/采集 */
#define APP_TERM_TASK_PRIO     5U

static uint8_t s_term_stack[APP_TERM_STACK_SIZE];

/* 终端任务入口：每 1ms tick 一次，exit 后自然退出 */
static void app_term_task(void *arg)
{
    (void)arg;

    s_term_running = true;
    ros_puts("term: ready on UART1 (115200), type 'help'\r\n");

    while (s_term_running && s_term.running) {
        (void)terminal_tick(&s_term);
        ros_sleep_ms(1U);
    }

    ros_puts("term: stopped\r\n");
    s_term_running = false;
}

int app_term_init(hal_uart_t *uart)
{
    if (uart == NULL) {
        return -1;
    }
    if (s_inited) {
        return 0;
    }

    /* attach 模式：不接管 UART 所有权，close 只解绑 */
    if (uart_stream_attach(&s_term_stream, uart, 3000U) != 0) {
        return -1;
    }

    if (terminal_init(&s_term, (stream_t *)&s_term_stream,
                      (stream_t *)&s_term_stream, "> ") != 0) {
        uart_stream_close(&s_term_stream);
        return -1;
    }

    if (ros_task_create(&s_term_task, "term", APP_TERM_TASK_PRIO,
                        app_term_task, NULL,
                        s_term_stack, sizeof(s_term_stack)) != ROS_OK) {
        terminal_deinit(&s_term);
        uart_stream_close(&s_term_stream);
        return -2;
    }

    s_inited = true;
    return 0;
}

void app_term_deinit(void)
{
    if (!s_inited) {
        return;
    }
    s_term_running = false;
    terminal_stop(&s_term);
}
