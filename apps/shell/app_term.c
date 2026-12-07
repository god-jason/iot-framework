/*
 * app_term.c - 终端接入（结构与 apps/f103rc/app_term.c 一致）
 *
 * 流程：
 *   app_term_init(io)
 *     ├─ terminal_init(&term, io, io, "> ")
 *     └─ ros_task_create(app_term_task, "term", ...)
 *
 *   app_term_task
 *     └─ while (running) { terminal_tick(&term); ros_sleep_ms(1); }
 *        terminal_tick 内部：
 *          1. 驱动持续命令（如 sleep）
 *          2. stream_read(..., timeout=0) 只取已缓存的数据，逐行执行
 *             → terminal_exec_line（命令解析 + cmd_run + exit/error 打印）
 *
 * PC 平台 io 取 ros_io_platform_default()（stdin/stdout），
 * 避免和网关/Modbus 占用的 hal_uart UART1 冲突。
 */

#include "app_term.h"

#include "terminal.h"
#include "ros.h"
#include "ros_io.h"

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
 * app_term_init - 启动终端
 *
 * @io 终端流；NULL 时取平台默认 stdio
 *
 * 返回：
 *   0  成功
 *  -1  io 不可用 / terminal_init 失败
 *  -2  ros_task_create 失败
 */
int app_term_init(stream_t *io)
{
    if (io == NULL) {
        io = ros_io_platform_default();
    }
    if (io == NULL) {
        return -1;
    }

    if (terminal_init(&s_term, io, io, "> ") != 0) {
        return -1;
    }

    /* 启动终端任务 */
    if (ros_task_create(&s_term_task, "term", APP_TERM_TASK_PRIO,
                        app_term_task, NULL,
                        s_term_stack, sizeof(s_term_stack)) != ROS_OK) {
        terminal_deinit(&s_term);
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
