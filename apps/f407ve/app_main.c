/*
 * app_main.c - STM32F407VET6 开发板（ML307 4G）应用入口（与 apps/shell 同构）
 *
 * 由板级 main 创建为 app 任务，依次完成：
 *   1. 内存池 -> banner / version
 *   2. 配置（内部 Flash）-> 板级设备（LED/风扇/步进/心跳）
 *   3. 命令注册（cfg/date/fs/gpio/ping/执行器/gw，本文件集中登记）
 *   4. 文件系统（SPI Flash）-> Modbus RTU 从站 + 协议注册
 *   5. 网关：gateway_start()（加载 link/device/model 并周期采集）
 *   6. UART1 终端（stream_t 驱动）-> ML307 模组（at 引擎 + PDP）
 *   7. 平台接入：master_init(NULL)，主循环 master_tick（自动重连）
 *      以及 modbus_server_default_tick（从站收包/应答）
 *
 * 注意：F407 的 USART2 走 Cube HAL 轮询收字节（at 引擎已适配），
 *       PA2/PA3 与 PWM 编号 2/3 冲突，接模组时这两路 PWM 不可用。
 */

#include "hal.h"
#include "ros.h"
#include "common.h"
#include "app.h"
#include "board.h"
#include "command.h"
#include "config_cmd.h"
#include "datetime_cmd.h"
#include "encoder_cmd.h"
#include "fan_cmd.h"
#include "fs_cmd.h"
#include "gateway_cmd.h"
#include "gpio_cmd.h"
#include "motor_cmd.h"
#include "net_cmd.h"
#include "servo_cmd.h"
#include "stepper_cmd.h"
#include "boot_kv.h"
#include "config.h"
#include "config_fkv.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "app_device.h"
#include "fs_mfs.h"
#include "config_modbus.h"
#include "terminal_default.h"
#include "banner.h"
#include "gateway.h"
#include "log.h"
#include "master.h"
#include "ros_mem.h"
#include "ml307.h"
#include "modbus_protocol.h"
#include "modbus_server_default.h"
#include "uart_stream.h"
#include "version.h"

/* 内核内存池：大小取 xmake 中的 ROS_MEM_HEAP_SIZE（F4 默认 64KB） */
#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (64U * 1024U)
#endif
static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

static uart_stream_t s_term_stream;         /* UART1 -> stream，交给 terminal_default */

/* SPI Flash 文件系统参数：SPI1 + PA15 片选，W25Q16 整片 2MB */
static const fs_mfs_cfg_t s_fs_cfg = {
    .mount = "/",
    .spi_id = 0U,
    .cs_pin = HAL_PIN(0, 15),
    .baudrate = 10000000U,
    .partition_size = 2048U * 1024U,
    .sector_size = 4096U
};

/* 配置：初始化 FKV 后端并注册配置类型 */
static int app_config_init(void)
{
    if (boot_kv_init() != 0) {
        return -1;
    }
    (void)config_fkv_init(boot_kv());

    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);
    return 0;
}

/* 命令集中注册：放在文件系统初始化之前，终端随时可用 */
static void app_register_commands(void)
{
    (void)config_cmd_register();        /* cfg */
    (void)datetime_cmd_register();      /* date */
    (void)fs_cmd_register();            /* ls/cat/put/run/... */
    (void)gpio_cmd_register();          /* gpio */
    (void)net_cmd_register();           /* ping */

    fan_cmd_register();                 /* fan */
    encoder_cmd_register();             /* encoder */
    motor_cmd_register();               /* motor */
    servo_cmd_register();               /* servo */
    stepper_cmd_register();             /* stepper */

    (void)gateway_cmd_register();       /* gw status/load/poll/report */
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

    (void)ros_mem_init(s_mem_pool, sizeof(s_mem_pool));

    banner_print();
    version_print();

    /* 内部 Flash 配置：加载（或默认）并记录本次启动 */
    (void)app_config_init();

    app_device_init();

    app_register_commands();

    ros_puts("ml307 demo app ready: type 'help' for commands\r\n");

    (void)fs_mfs_init(&s_fs_cfg);

    /* Modbus RTU 从站（按配置打开串口）+ 协议注册 */
    app_modbus_init();
    (void)modbus_protocol_register();

    /* 采集网关：加载配置并创建采集任务 */
    if (gateway_start() != GATEWAY_OK) {
        ros_printf("gateway: start failed\n");
    }

    /* 终端：UART1（board_uart1）包装成 stream，由主循环 tick 驱动 */
    if (uart_stream_attach(&s_term_stream, board_uart1(), 3000U) != 0 ||
        terminal_default_init((stream_t *)&s_term_stream) != 0) {
        ros_printf("term: init failed\n");
    }

    /* ML307：AT 引擎 + PDP；失败只跑本地功能 */
    ml307_set_uart(board_uart2());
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
