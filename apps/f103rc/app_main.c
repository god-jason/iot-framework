/*
 * app_main.c - STM32F103RCT6 开发板应用入口（与 apps/shell 同构）
 *
 * 由板级 main 创建为 app 任务，依次完成：
 *   1. 内存池 -> banner / version
 *   2. UART1(115200，日志) / UART2(115200，ML307) -> 板级设备（蜂鸣器）
 *   3. 命令注册（cfg / gpio / 执行器，本文件集中登记）
 *   4. 配置（KV）-> Modbus RTU 从站（modbus_server_default）+ 协议注册
 *   5. 网关：gateway_start()（加载 link/device/model 并周期采集）
 *   6. UART1 终端（stream_t 驱动）-> ML307 模组（at 引擎 + PDP）
 *   7. 平台接入：master_init(NULL)，主循环 master_tick（自动重连）
 *   8. 主循环：驱动 Modbus 从站 tick 与平台收发
 *
 * 平台 MQTT 由 ML307 后端提供（src/network/ml307/ml307_mqtt.c 实现 mqtt_* 接口），
 * 因此不需要链接 src/protocols/mqtt。
 */

#include "hal.h"
#include "ros.h"
#include "common.h"
#include "app.h"
#include "command.h"
#include "config_cmd.h"
#include "fan_cmd.h"
#include "encoder_cmd.h"
#include "motor_cmd.h"
#include "servo_cmd.h"
#include "stepper_cmd.h"
#include "boot_kv.h"
#include "config.h"
#include "config_fkv.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "app_device.h"
#include "config_modbus.h"
#include "terminal_default.h"
#include "app_uart.h"
#include "banner.h"
#include "gateway.h"
#include "log.h"
#include "master.h"
#include "libc/mem.h"
#include "ml307.h"
#include "modbus_protocol.h"
#include "modbus_server_default.h"
#include "ros.h"
#include "uart_stream.h"
#include "version.h"

/* 内核内存池：大小取 xmake 中的 ROS_MEM_HEAP_SIZE（F1 默认 12288） */
#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (12U * 1024U)
#endif
static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

static uart_stream_t s_term_stream;         /* UART1 -> stream，交给 terminal_default */

/* 配置：初始化 FKV 后端并注册配置类型 */
static int app_config_init(void)
{
    if (boot_kv_init() != 0) {
        return -1;
    }
    (void)config_fkv_init(boot_kv());

    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);
    CFG_REGISTER(GATEWAY_CFG_KEY_LINKS, links_t, 0x0200U);
    CFG_REGISTER(GATEWAY_CFG_KEY_DEVICES, devices_t, 0x0300U);
    /* 物模型不在此注册：网关按设备 product_id 依次注册 thing_model_t
     * （key = pid，寄存器地址 0xF000、0xF100、0xF200 ...） */
    return 0;
}

/* 命令集中注册：各组件不再隐式注册 */
static void app_register_commands(void)
{
    (void)config_cmd_register();        /* cfg */

    fan_cmd_register();                 /* fan */
    encoder_cmd_register();             /* encoder */
    motor_cmd_register();               /* motor */
    servo_cmd_register();               /* servo */
    stepper_cmd_register();             /* stepper */
}

/* Modbus RTU 从站：按配置打开串口，并把配置项映射到保持寄存器 */
static void app_modbus_init(void)
{
    modbus_server_t *srv;
    modbus_reg_range_t range = {0};

    if (modbus_server_default_init() != 0) {
        LOG_ERROR("modbus", "rtu server init failed");
        return;
    }
    srv = modbus_server_default_instance();
    if (srv == NULL) {
        return;
    }

    /* 整段保持寄存器（0..65534）交给配置映射回调 */
    range.type = MODBUS_REG_HOLDING;
    range.addr = 0U;
    range.qty = 0xFFFFU;
    range.read_cb = config_modbus_read_regs;
    range.write_cb = config_modbus_write_regs;
    if (modbus_server_register_range(srv, &range) != 0) {
        LOG_ERROR("modbus", "register cfg range failed");
        return;
    }

    LOG_INFO("modbus", "rtu slave running (uart%u addr=%u)",
          (unsigned)modbus_server_default_config()->uart,
          (unsigned)modbus_server_address(srv));
}

void app_main(void *arg)
{
    (void)arg;

    (void)libc_mem_init(s_mem_pool, sizeof(s_mem_pool));

    app_uart_init();                    /* UART1 115200 / UART2 115200 */
    LOG_INFO("app", "uart init done");
    app_uart_rs485_test_init();         /* USART3 RS485 回环（DE=PB2） */
    LOG_INFO("app", "rs485 test init done");
    app_device_io_test_init();          /* 继电器 + PA15 输入 */
    LOG_INFO("app", "io test init done");
    /* NTC 测温测试暂时关闭：恢复时取消下面两行注释即可 */
    /* app_device_ntc_test_init(); */
    /* LOG_INFO("app", "ntc test init done"); */
    app_device_display_key_test_init(); /* TM1668 屏与按键（PB5/6/7） */
    LOG_INFO("app", "disp test init done");

    /* 探针：确认 hal_delay_us（DWT µs 计时）在 F1 上是否能正常返回 */
    LOG_INFO("app", "probe t1=%u t2=%u tick=%u",
             (unsigned)ros_port_trace_time_us(), (unsigned)ros_port_trace_time_us(),
             (unsigned)ros_tick_get());
    LOG_INFO("app", "hal_delay_us probe begin");
    hal_delay_us(10U);
    LOG_INFO("app", "hal_delay_us probe end");

    banner_print();
    version_print();

    app_register_commands();

    if (app_config_init() != 0) {
        puts("app: config init failed");
    }

    /* Modbus RTU 从站（按配置打开串口）+ 协议注册
     * 测试期暂停：Modbus 默认口就是 USART3，会和上面的 RS485 回环测试抢同一个串口。
     * 测试完成后恢复这行即可。 */
    /* app_modbus_init(); */
    (void)modbus_protocol_register();

    /* 采集网关：加载配置并创建采集任务
     * 测试期暂停：网关会按 KV 里的链路配置重新打开串口，
     * 若链路占用 uart 0（USART1 控制台）会把它关掉，控制台日志随之消失。
     * 测试完成后恢复这段即可。 */
    /* if (gateway_start() != GATEWAY_OK) {
        printf("gateway: start failed\n");
    } */

    /* 终端：UART1（app_uart_console）包装成 stream，由主循环 tick 驱动 */
    if (uart_stream_attach(&s_term_stream, app_uart_console(), 3000U) != 0 ||
        terminal_default_init((stream_t *)&s_term_stream) != 0) {
        printf("term: init failed\n");
    }

    /* ML307：与 f407ve 相同的初始化方式（AT 引擎 + PDP），失败只跑本地功能 */
    ml307_set_uart(app_uart_ml307());
    if (ml307_ensure() != 0) {
        LOG_WARN("master", "4G link not ready, platform disabled");
    } else {
        (void)master_init(NULL);        /* 首连与重连都在 master_tick 内 */
    }

    /* app 任务兼作 Modbus 从站、终端与平台收发循环 */
    for (;;) {
        modbus_server_default_tick();
        master_tick();
        terminal_default_tick();
        ros_sleep_ms(1U);
    }
}
