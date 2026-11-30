/*
 * app_main.c - STM32F103CBT6 开发板 ML307(4G) 演示应用入口
 *
 * 由平台 main 创建为 app 任务，依次完成：
 *   1. app_uart_init()    UART1 日志、UART2 ML307
 *   2. app_device_init()  LED / PWM / 风扇 / 步进 / 心跳任务
 *   3. app_sched_start()  定时任务演示 + 常驻喂 RTC 时间（不返回）
 *
 * 本目标为精简固件：不编译 roshell / 文件系统 / 各类命令（app_cmd.c、
 * app_shell.c、app_ml307.c 未加入构建）。
 */

#include "app.h"
#include "app_uart.h"
#include "app_device.h"
#include "app_sched.h"
#include "version.h"

void app_main(void *arg)
{
    (void)arg;

    app_uart_init();
    version_print();
    app_device_init();
    app_sched_start();          /* 不返回 */
}
