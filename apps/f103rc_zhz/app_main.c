/*
 * app_main.c - STM32F103RC 温控器（f103rc_zhz）
 *
 * 由板级 main 创建为 app 任务，依次完成：
 *   1. 内存池
 *   2. 串口：UART1 日志、USART3 RS485（Modbus 从站）
 *   3. 配置：KV 后端 + 配置注册（保持寄存器 0x0000 起）
 *   4. 输出：蜂鸣器/继电器/门检测（含开机提示音）
 *   5. 采集：四路 NTC（A/B/C/H）
 *   6. 面板：TM1668 数码管与 4 键
 *   7. Modbus：配置（保持寄存器）+ 工作状态（输入寄存器）
 *   8. GUI：温控逻辑、显示与菜单任务
 *   9. 主循环：驱动 Modbus 从站 tick
 *
 * 从 lhz-stm8 温控器移植的核心功能：参数配置/Modbus、NTC 测温、
 * 显示与按键菜单、蜂鸣器、温度控制风扇、过温报警/跳闸、开门跳闸。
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
#include "libc/mem.h"
#include "log.h"
#include "modbus_server.h"
#include "modbus_server_registers.h"
#include "stream.h"
#include "uart_stream.h"
#include "version.h"

#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (12U * 1024U)
#endif

static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

static uart_stream_t   s_rs485_stream;
static modbus_server_t *s_srv;

/* Modbus 从站：配置用保持寄存器，状态用输入寄存器 */
static void app_modbus_init(void)
{
    modbus_reg_range_t range;

    if (uart_stream_attach(&s_rs485_stream, app_uart_rs485(), 20U) != 0) {
        LOG_ERROR("modbus", "attach rs485 failed");
        return;
    }

    s_srv = modbus_server_create((stream_t *)&s_rs485_stream);
    if (s_srv == NULL) {
        LOG_ERROR("modbus", "create server failed");
        return;
    }
    modbus_server_set_address(s_srv, (uint8_t)app_cfg()->slave_addr);

    /* 配置：保持寄存器（读内存副本，写后立即落盘） */
    range.type = MODBUS_REG_HOLDING;
    range.addr = APP_CFG_ADDR;
    range.qty = (uint16_t)app_cfg_field_count();
    range.data = NULL;
    range.bits = NULL;
    range.read_cb = app_cfg_read_regs;
    range.write_cb = app_cfg_write_regs;
    range.user = NULL;
    if (modbus_server_register_range(s_srv, &range) != 0) {
        LOG_ERROR("modbus", "register cfg range failed");
    }

    /* 状态：输入寄存器（只读） */
    range.type = MODBUS_REG_INPUT;
    range.addr = APP_STATE_ADDR;
    range.qty = (uint16_t)app_state_reg_count();
    range.read_cb = app_state_read_regs;
    range.write_cb = NULL;
    if (modbus_server_register_range(s_srv, &range) != 0) {
        LOG_ERROR("modbus", "register state range failed");
    }

    LOG_INFO("modbus", "rtu slave addr=%u cfg_regs=%u state_regs=%u",
             (unsigned)modbus_server_address(s_srv),
             (unsigned)app_cfg_field_count(), (unsigned)app_state_reg_count());
}

void app_main(void *arg)
{
    uint8_t addr;

    (void)arg;

    (void)libc_mem_init(s_mem_pool, sizeof(s_mem_pool));

    app_uart_init();                    /* UART1 日志 + USART3 RS485 */
    (void)app_cfg_init();               /* KV + 配置注册 */
    app_device_init();                  /* 门输入 PA15 + 蜂鸣器 PC7 */
    app_relay_init();                   /* 5 路继电器 */
    app_sensor_init();                  /* 四路 NTC */
    app_display_key_init();             /* TM1668 屏与按键 */
    app_modbus_init();                  /* Modbus 从站 */
    app_gui_init();                     /* 温控逻辑与显示 */

    banner_print();
    version_print();

    addr = (uint8_t)app_cfg()->slave_addr;
    for (;;) {
        if (s_srv != NULL) {
            /* 运行中改了从站地址：立即生效 */
            if (modbus_server_address(s_srv) != addr) {
                addr = (uint8_t)app_cfg()->slave_addr;
                modbus_server_set_address(s_srv, addr);
                LOG_INFO("modbus", "addr -> %u", (unsigned)addr);
            }
            (void)modbus_server_tick(s_srv);
        }
        ros_sleep_ms(1U);
    }
}
