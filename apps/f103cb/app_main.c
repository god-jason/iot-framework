/*
 * app_main.c - STM32F103CBT6 开发板应用入口
 *
 * 由平台 main 创建为 app 任务，依次完成：
 *   1. app_uart_init()    UART1 9600（Modbus RTU + 日志）、UART2 ML307
 *   2. version_print()    版本信息
 *   3. app_config_init()  KV 配置加载（master 平台参数 / modbus 从站参数）
 *   4. app_device_init()  LED / PWM / 风扇 / 步进 / 心跳任务
 *   5. app_master_init()  平台参数校验（4G/MQTT 链路后续接入）
 *   6. app_modbus_init()  Modbus RTU 从站任务，常驻
 *   7. app_gateway_init() 注册网关 links/devices/model loader（不启动采集）
 *   8. app_ml307_init()   ML307 模组 AT 握手 / PDP / net 后端
 *
 * 本目标为精简固件：不编译 roshell / 文件系统 / 各类 shell 命令
 * （app_cmd.c 未加入构建）。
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
#include "ros.h"
#include "version.h"

void app_main(void *arg)
{
    (void)arg;

    app_uart_init();
    version_print();

    if (app_config_init() != 0) {
        ros_puts("app: config init failed");
    }

    app_device_init();
    (void)app_master_init();
    app_modbus_init();
    (void)app_gateway_init();
    (void)app_ml307_init();

    /* 启动 UART1 终端（与 Modbus RTU 共用 UART1 9600）
     * 失败不影响主流程，只是没了命令行界面 */
    if (app_term_init(app_uart_console()) != 0) {
        ros_puts("app: term init failed");
    }

    for (;;) {
        ros_sleep_ms(1000U);
    }
}
