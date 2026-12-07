/*
 * app_term.c - UART 终端接入（与 apps/f103rc/app_term.c 一致）
 *
 * 流程：
 *   app_main 初始化 uart0 → app_term_init(&s_uart)
 *     ├─ uart_stream_attach 把已初始化的 UART 嵌成 stream（不接管所有权）
 *     ├─ terminal_init(&term, in, out, "> ")
 *     └─ ros_task_create(app_term_task, "term", ...)
 *
 *   app_term_task
 *     └─ while (running) { terminal_tick(&term); ros_sleep_ms(1); }
 *
 * PC 平台 uart0（id 0）就是 stdin/stdout；uart1..5 是 TCP 模拟串口，
 * 供网关采集使用，二者互不占用。
 */

#include "app_term.h"

#include "terminal.h"
#include "uart_stream.h"
#include "ros.h"

/* 单例：应用只有一个终端控制台 */
static uart_stream_t  s_term_stream;
static terminal_t     s_term;
static ros_task_t     s_term_task;
static bool           s_inited;
static volatile bool  s_term_running;

/* 终端任务栈大小：PC 命令（fs/gateway 等）比 MCU 重，留 4KB */
#define APP_TERM_STACK_SIZE    4096U
/* 优先级：低于 app 主任务，保证采集/Modbus 优先 */
#define APP_TERM_TASK_PRIO     5U

static uint8_t s_term_stack[APP_TERM_STACK_SIZE];

/*
 * app_term_task - 终端任务入口
 *
 * 纯协作式 tick：每 1ms terminal_tick 一次，驱动持续命令 + 非阻塞读一行。
 * exit 命令会触发 terminal_stop，term.running = false → while 退出 → 任务结束。
 */
static void app_term_task(void *arg)
{
    (void)arg;
    s_term_running = true;

    ros_puts("term: ready (type 'help' for commands, 'exit' to quit)\r\n");

    while (s_term_running && s_term.running) {
        (void)terminal_tick(&s_term);
        ros_sleep_ms(1U);
    }

    ros_puts("term: stopped\r\n");
    s_term_running = false;

    /* PC 示例：exit 结束终端后直接停止内核，进程随之退出 */
    ros_stop();
}

/*
 * app_term_init - 启动终端
 *
 * @uart 已初始化的 UART 句柄（uart0）
 *
 * 返回：
 *   0  成功
 *  -1  uart NULL / uart_stream_attach 失败 / terminal_init 失败
 *  -2  ros_task_create 失败
 */
int app_term_init(hal_uart_t *uart)
{
    if (uart == NULL) {
        return -1;
    }

    /* attach 模式：不接管 UART 所有权，close 只解绑
     * 3000ms 为写超时；读超时由 terminal_tick 每次传 0（只取缓存） */
    if (uart_stream_attach(&s_term_stream, uart, 3000U) != 0) {
        return -1;
    }

    if (terminal_init(&s_term, (stream_t *)&s_term_stream,
                      (stream_t *)&s_term_stream, "> ") != 0) {
        uart_stream_close(&s_term_stream);
        return -1;
    }

    /* 启动终端任务 */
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

/* app_term_deinit - 请求终端任务退出（设 running=false） */
void app_term_deinit(void)
{
    if (!s_inited) return;
    s_term_running = false;
    terminal_stop(&s_term);
}
