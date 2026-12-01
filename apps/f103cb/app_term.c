/*
 * app_term.c - F103CB UART1 终端接入
 *
 * 流程：
 *   app_uart_init()  已初始化 UART1 9600 8N1 → 返回 hal_uart_t*
 *   app_term_init()
 *     ├─ uart_stream_attach 把已初始化的 UART1 嵌成 stream（不接管所有权）
 *     ├─ terminal_init(&term, in, out, "> ")
 *     └─ ros_task_create(app_term_task, "term", ..., 1024, ROS_PRIO_BELOW_NORMAL)
 *
 *   app_term_task
 *     └─ while (running) { terminal_tick(&term); ros_sleep_ms(1); }
 *        terminal_tick 内部：
 *          1. 驱动持续命令（如 sleep）
 *          2. stream_read(..., timeout=0) 只取 UART 已缓存的数据，逐行执行
 *             → terminal_exec_line（命令解析 + cmd_run + exit/error 打印）
 *
 * UART1 同时被 Modbus RTU 和终端使用：
 *   HAL 层的 hal_uart_t 内部有一个 1 字节中断环形缓冲，
 *   hal_uart_read_ex（Modbus）和 hal_uart_read（terminal 经 stream 调）
 *   都从同一个缓冲取数据。两者协议完全不同：
 *     - Modbus RTU 帧：静默 3.5 字符时间的帧间隔切帧
 *     - Terminal：\r\n 切行
 *   当 Modbus 主站不发命令时，UART1 空闲，终端独占；
 *   当终端用户正在输入、Modbus 主站突然发帧时，
 *   Modbus 的帧头字节会被终端 stream_gets 消费，
 *   Modbus 从站本帧丢失 → 等下一个 Modbus 帧重新同步。
 *   这是当前版本已知的取舍（工业现场一般不会两者同时高频使用）。
 *
 * 如果后续要让两者严格互斥，可以加一个"谁占用 UART1"的仲裁器
 * （Modbus 请求期间 stream 停止读取）。当前先跑通再优化。
 */

#include "app_term.h"

#include "terminal.h"
#include "uart_stream.h"
#include "ros.h"

#include <string.h>

/* 单例：F103CB 只有一个 UART1 作为终端控制台 */
static uart_stream_t  s_term_stream;
static terminal_t     s_term;
static ros_task_t     s_term_task;
static bool           s_inited;
static volatile bool  s_term_running;

/* 终端任务栈大小：持续命令（sleep）用 cmd_ctx_t，不需要很大 */
#define APP_TERM_STACK_SIZE    1024U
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

    /* 打一个启动提示（走 UART1） */
    ros_puts("term: ready on UART1 (9600)\r\n");

    while (s_term_running && s_term.running) {
        (void)terminal_tick(&s_term);
        ros_sleep_ms(1U);
    }

    ros_puts("term: stopped\r\n");
    s_term_running = false;
}

/*
 * app_term_init - 启动终端
 *
 * @uart 已初始化的 UART1 句柄（来自 app_uart_console()）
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

    /* 启动终端任务（静态栈 1KB） */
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

/* app_term_deinit - 请求终端任务退出（设 running=false）
 *
 * 注意：任务还在跑，只是循环里看到 s_term_running=false 就退出。
 * 如果需要同步等待任务结束，用 ros_task_wait。 */
void app_term_deinit(void)
{
    if (!s_inited) return;
    s_term_running = false;
    terminal_stop(&s_term);
}
