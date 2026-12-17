/*
 * app_main.c - STM32F103RC 温控器（f103rc_zhz）
 *
 * 初始化顺序：
 *   1. 内存池
 *   2. 串口：UART1 日志、UART2 ML307（复位 PA11）、UART4 RS485-1（DE=PA1）、
 *      USART3 RS485-2（DE=PB2，Modbus 从站）
 *   3. 配置：KV 后端 + 温控配置注册（0x0000 起）+ 框架配置（0x0200 起）
 *   4. 输出：5 路继电器（app_relay）、门输入 PA15 与蜂鸣器 PB12（app_device）
 *   5. 采集：四路 NTC（A/B/C/H）
 *   6. 面板：TM1668 数码管与 4 键
 *   7. Modbus：温控配置（0x0000）+ 手动控制（0x0100）+ 框架配置（0x0200）
 *      + 状态（输入寄存器 0x0000）
 *   8. GUI：温控逻辑、菜单、显示、测试页
 *   9. 平台：gateway（采集网关）+ UART1 终端 + ML307 4G + master 平台接入
 *  10. 主循环：Modbus tick、master_tick、terminal_default_tick
 *
 * 框架配置（modbus/master/gateway）与温控配置共用保持寄存器空间，
 * 为避免地址冲突，温控占 0x0000~0x0014、手动控制占 0x0100，
 * 框架配置从 0x0200 起分配。
 */

#include "hal.h"
#include "ros.h"
#include "common.h"

#include "app_cfg.h"
#include "app_device.h"
#include "app_display_key.h"
#include "app_gui.h"
#include "app_relay.h"
#include "app_sensor.h"
#include "app_uart.h"
#include "banner.h"
#include "config.h"
#include "config_cmd.h"
#include "config_fkv.h"
#include "config_modbus.h"
#include "gateway.h"
#include "libc/mem.h"
#include "log.h"
#include "master.h"
#include "master_config.h"
#include "ml307.h"
#include "modbus_server.h"
#include "modbus_server_config.h"
#include "modbus_server_registers.h"
#include "stream.h"
#include "terminal_default.h"
#include "uart_stream.h"
#include "version.h"

#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (12U * 1024U)
#endif

/* 框架配置项的保持寄存器起始地址（与温控配置错开） */
#define CFG_ADDR_MODBUS_SERVER  0x0200U
#define CFG_ADDR_MASTER         0x0300U
#define CFG_ADDR_GW_LINKS       0x0400U
#define CFG_ADDR_GW_DEVICES     0x0500U
#define CFG_FRAMEWORK_ADDR      CFG_ADDR_MODBUS_SERVER
#define CFG_FRAMEWORK_QTY       0x0400U

static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

static uart_stream_t    s_rs485_stream;
static uart_stream_t    s_term_stream;
static modbus_server_t *s_srv;

/* 注册一段寄存器区间 */
static int app_modbus_register(modbus_server_t *srv, modbus_reg_type_e type,
                               uint16_t addr, uint16_t qty,
                               modbus_server_read_cb rd, modbus_server_write_cb wr)
{
    modbus_reg_range_t range;

    range.type = type;
    range.addr = addr;
    range.qty = qty;
    range.data = NULL;
    range.bits = NULL;
    range.read_cb = rd;
    range.write_cb = wr;
    range.user = NULL;
    return modbus_server_register_range(srv, &range);
}

static void app_modbus_init(void)
{
    if (uart_stream_attach(&s_rs485_stream, app_uart_rs485_2(), 20U) != 0) {
        LOG_ERROR("modbus", "attach rs485-2 failed");
        return;
    }

    s_srv = modbus_server_create((stream_t *)&s_rs485_stream);
    if (s_srv == NULL) {
        LOG_ERROR("modbus", "create server failed");
        return;
    }
    modbus_server_set_address(s_srv, (uint8_t)app_cfg()->slave_addr);

    /* 温控配置：保持寄存器 0x0000.. */
    if (app_modbus_register(s_srv, MODBUS_REG_HOLDING, APP_CFG_ADDR,
                            (uint16_t)app_cfg_field_count(),
                            app_cfg_read_regs, app_cfg_write_regs) != 0) {
        LOG_ERROR("modbus", "register cfg range failed");
    }
    /* 手动控制：保持寄存器 0x0100 */
    if (app_modbus_register(s_srv, MODBUS_REG_HOLDING, APP_CTRL_ADDR, 1U,
                            app_ctrl_read_regs, app_ctrl_write_regs) != 0) {
        LOG_ERROR("modbus", "register ctrl range failed");
    }
    /* 框架配置（modbus/master/gateway）：保持寄存器 0x0200 起 */
    if (app_modbus_register(s_srv, MODBUS_REG_HOLDING, CFG_FRAMEWORK_ADDR,
                            CFG_FRAMEWORK_QTY,
                            config_modbus_read_regs, config_modbus_write_regs) != 0) {
        LOG_ERROR("modbus", "register framework range failed");
    }
    /* 状态：输入寄存器 0x0000.. */
    if (app_modbus_register(s_srv, MODBUS_REG_INPUT, APP_STATE_ADDR,
                            (uint16_t)app_state_reg_count(),
                            app_state_read_regs, NULL) != 0) {
        LOG_ERROR("modbus", "register state range failed");
    }

    LOG_INFO("modbus", "rtu slave addr=%u cfg=%u state=%u",
             (unsigned)modbus_server_address(s_srv),
             (unsigned)app_cfg_field_count(), (unsigned)app_state_reg_count());
}

/* 框架配置注册：地址与温控配置错开，供 cfg 命令与 Modbus 映射使用 */
static void app_framework_config_register(void)
{
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, CFG_ADDR_MODBUS_SERVER);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, CFG_ADDR_MASTER);
    CFG_REGISTER(GATEWAY_CFG_KEY_LINKS, links_t, CFG_ADDR_GW_LINKS);
    CFG_REGISTER(GATEWAY_CFG_KEY_DEVICES, devices_t, CFG_ADDR_GW_DEVICES);
}

/* 平台接入：采集网关 + 终端 + 4G 模组 + master */
static void app_platform_init(void)
{
    (void)config_cmd_register();            /* cfg 命令 */

    if (gateway_start() != GATEWAY_OK) {
        LOG_WARN("gateway", "start failed");
    }

    if (uart_stream_attach(&s_term_stream, app_uart_console(), 3000U) != 0 ||
        terminal_default_init((stream_t *)&s_term_stream) != 0) {
        LOG_WARN("term", "init failed");
    }

    ml307_set_uart(app_uart_ml307());
    if (ml307_ensure() != 0) {
        LOG_WARN("master", "4G link not ready, platform disabled");
    } else {
        (void)master_init(NULL);
    }
}

void app_main(void *arg)
{
    app_cfg_t *cfg;
    uint8_t addr;

    (void)arg;

    (void)libc_mem_init(s_mem_pool, sizeof(s_mem_pool));

    app_uart_init();                    /* UART1/2 + 双路 RS485 + PA11 */
    (void)app_cfg_init();               /* KV + 温控配置注册 */
    app_framework_config_register();    /* 框架配置注册（0x0200 起） */
    app_relay_init();                   /* 5 路继电器 */
    app_device_init();                  /* 门输入 PA15 + 蜂鸣器 PB12 */
    app_sensor_init();                  /* 四路 NTC */
    app_display_key_init();             /* TM1668 屏与按键 */

    /* 按配置应用 RS485 通讯参数（默认 115200/无校验时不动作） */
    cfg = app_cfg();
    (void)app_uart_reconfigure(app_uart_baud_at((uint8_t)cfg->baud_idx),
                               (uint8_t)cfg->parity);

    app_modbus_init();                  /* Modbus 从站（RS485-2） */
    app_gui_init();                     /* 温控逻辑与显示 */

    banner_print();
    version_print();

    app_platform_init();                /* gateway / terminal / ML307 / master */

    addr = (uint8_t)cfg->slave_addr;
    for (;;) {
        if (s_srv != NULL) {
            if (modbus_server_address(s_srv) != addr) {
                addr = (uint8_t)app_cfg()->slave_addr;
                modbus_server_set_address(s_srv, addr);
                LOG_INFO("modbus", "addr -> %u", (unsigned)addr);
            }
            (void)modbus_server_tick(s_srv);
        }
        master_tick();
        terminal_default_tick();
        ros_sleep_ms(1U);
    }
}
