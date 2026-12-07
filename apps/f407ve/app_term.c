/*
 * app_term.c - 终端接入（只依赖 stream_t）
 *
 * 流程：
 *   app_main 打开串口流（uart_stream_attach）
 *     ├─ app_term_init(stream)：terminal_init
 *     └─ app_term_start()：ros_task_create(app_term_task, "term", ...)
 *
 *   app_term_task
 *     └─ while (running) { terminal_tick(&term); ros_sleep_ms(1); }
 *
 * 终端不接管流的所有权；UART/流的打开与关闭由 app_main 负责。
 */

#include "app_term.h"

#include "terminal.h"
#include "ros.h"

/* 单例：应用只有一个终端控制台 */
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
 * app_term_init - 初始化终端（不创建任务）
 *
 * @io 读写共用的字节流（如 uart0 的 uart_stream）；所有权归调用方
 *
 * 返回：0 成功；-1 参数非法或 terminal_init 失败。
 */
int app_term_init(stream_t *io)
{
    if (io == NULL) {
        return -1;
    }
    if (terminal_init(&s_term, io, io, "> ") != 0) {
        return -1;
    }
    s_inited = true;
    return 0;
}

/* app_term_start - 创建终端任务 */
int app_term_start(void)
{
    if (!s_inited) {
        return -1;
    }
    if (ros_task_create(&s_term_task, "term", APP_TERM_TASK_PRIO,
                        app_term_task, NULL,
                        s_term_stack, sizeof(s_term_stack)) != ROS_OK) {
        terminal_deinit(&s_term);
        s_inited = false;
        return -2;
    }
    return 0;
}

/* app_term_deinit - 请求终端任务退出（设 running=false） */
void app_term_deinit(void)
{
    if (!s_inited) {
        return;
    }
    s_term_running = false;
    terminal_stop(&s_term);
}
