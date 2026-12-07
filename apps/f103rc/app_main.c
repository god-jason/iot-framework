/*
 * app_main.c - STM32F103RCT6 开发板应用入口
 *
 * 由平台 main 创建为 app 任务，依次完成：
 *   1. app_uart_init()    UART1 9600（Modbus RTU + 日志）、UART2 ML307
 *   2. version_print()    版本信息
 *   3. app_config_init()  KV 配置加载（master 平台参数 / modbus 从站参数）
 *   5. app_master_init()  平台参数校验（4G/MQTT 链路后续接入）
 *   6. app_modbus_init()  Modbus RTU 服务端任务，常驻
 *   7. app_gateway_init() 初始化并启动网关（加载 link/device/model、周期采集）
 *
 * 本目标为精简固件：不编译 roshell / 文件系统 / shell 命令
 * （app_cmd.c 不参与）；UART1 上运行终端（app_term.c）。
 */

#include "app.h"
#include "app_config.h"
#include "app_device.h"
#include "app_master.h"
#include "app_modbus.h"
#include "app_gateway.h"
#include "app_ml307.h"
#include "app_term.h"
#include "app_uart.h"
#include "modbus_protocol.h"
#include "ros.h"
#include "version.h"
#include "mem.h"

/* 内核内存池：大小取 xmake 中的 ROS_MEM_HEAP_SIZE（F1 默认 7168） */
#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (7U * 1024U)
#endif
static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

void app_main(void *arg)
{
    (void)arg;

    (void)mem_init(s_mem_pool, sizeof(s_mem_pool));

    app_uart_init();
    app_device_buzzer_init();       /* PB12 蜂鸣器：响 1s / 停 10s 循环 */
    version_print();
    (void)app_term_init(app_uart_console());   /* UART1 终端 */

    if (app_config_init() != 0) {
        ros_puts("app: config init failed");
    }

    (void)app_ml307_init();

    (void)app_gateway_init();

    app_modbus_init();
    (void)modbus_protocol_register();   /* modbus 协议入注册表 */
    (void)app_master_init();
    

    for (;;) {
        ros_sleep_ms(1000U);
    }
}
