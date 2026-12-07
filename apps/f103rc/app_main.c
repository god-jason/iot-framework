/*
 * app_main.c - STM32F103RCT6 开发板应用入口（与 apps/shell 同构）
 *
 * 由板级 main 创建为 app 任务，依次完成：
 *   1. 内存池 -> banner / version
 *   2. UART1(9600，日志) / UART2(115200，ML307) -> 板级设备（蜂鸣器）
 *   3. 命令注册（cfg / gpio / 执行器，本文件集中登记）
 *   4. 配置（KV）-> Modbus RTU 从站（modbus_server_default）+ 协议注册
 *   5. 网关：gateway_start()（加载 link/device/model 并周期采集）
 *   6. UART1 终端（stream_t 驱动）-> ML307 模组（at 引擎 + PDP）
 *   7. 主循环：驱动 Modbus 从站 tick
 *
 * 平台接入：本固件未编入 src/mqtt，master 只做参数校验（不建链）。
 */

#include "hal.h"
#include "ros.h"
#include "common.h"
#include "app.h"
#include "command.h"
#include "config_cmd.h"
#include "gpio_cmd.h"
#include "fan_cmd.h"
#include "encoder_cmd.h"
#include "motor_cmd.h"
#include "servo_cmd.h"
#include "stepper_cmd.h"
#include "app_config.h"
#include "app_device.h"
#include "app_modbus.h"
#include "app_term.h"
#include "app_uart.h"
#include "banner.h"
#include "gateway.h"
#include "log.h"
#include "master_config.h"
#include "mem.h"
#include "ml307_cmd.h"
#include "modbus_protocol.h"
#include "modbus_server_default.h"
#include "ros.h"
#include "uart_stream.h"
#include "version.h"

/* 内核内存池：大小取 xmake 中的 ROS_MEM_HEAP_SIZE（F1 默认 7168） */
#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (7U * 1024U)
#endif
static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

static uart_stream_t s_term_stream;         /* UART1 -> stream，交给 app_term */

/* 命令集中注册：各组件不再隐式注册 */
static void app_register_commands(void)
{
    (void)config_cmd_register();        /* cfg */
    (void)gpio_cmd_register();          /* gpio */

    fan_cmd_register();                 /* fan */
    encoder_cmd_register();             /* encoder */
    motor_cmd_register();               /* motor */
    servo_cmd_register();               /* servo */
    stepper_cmd_register();             /* stepper */
}

/* 平台参数校验（本固件未编入 net/mqtt，仅打印） */
static void app_master_check(void)
{
    const master_cfg_t *cfg = app_config_master();

    if (cfg == NULL) {
        LOG_E("master", "config not ready");
        return;
    }
    if (cfg->host[0] == '\0' || cfg->device_id[0] == '\0') {
        LOG_W("master", "host/device_id empty, platform disabled");
        return;
    }
    LOG_I("master", "platform %s:%u id=%s keepalive=%u (link reserved)",
          cfg->host, (unsigned)cfg->port, cfg->device_id,
          (unsigned)cfg->keepalive_s);
}

void app_main(void *arg)
{
    (void)arg;

    (void)mem_init(s_mem_pool, sizeof(s_mem_pool));

    app_uart_init();                    /* UART1 9600 / UART2 115200 */
    app_device_buzzer_init();           /* PB12 蜂鸣器 */

    banner_print();
    version_print();

    app_register_commands();

    if (app_config_init() != 0) {
        ros_puts("app: config init failed");
    }

    /* Modbus RTU 从站（按配置打开串口）+ 协议注册 */
    app_modbus_init();
    (void)modbus_protocol_register();

    /* 采集网关：加载配置并创建采集任务 */
    if (gateway_start() != GATEWAY_OK) {
        ros_printf("gateway: start failed\n");
    }

    /* 终端：UART1（app_uart_console）包装成 stream 交给 app_term */
    if (uart_stream_attach(&s_term_stream, app_uart_console(), 3000U) != 0 ||
        app_term_init((stream_t *)&s_term_stream) != 0 ||
        app_term_start() != 0) {
        ros_printf("term: init failed\n");
    }

    /* ML307：与 f407ve 相同的初始化方式（AT 引擎 + PDP），失败不影响本地功能 */
    ml307_cmd_set_uart(app_uart_ml307());
    if (ml307_cmd_ensure() != 0) {
        LOG_W("ml307", "4G link not ready");
    }

    app_master_check();

    /* app 任务兼作 Modbus 从站驱动循环（不再另建任务） */
    for (;;) {
        (void)modbus_server_default_tick();
        ros_sleep_ms(10U);
    }
}
