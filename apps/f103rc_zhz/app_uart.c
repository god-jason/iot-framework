/*
 * app_uart.c - 串口初始化（控制台 + RS485）
 *
 * USART1 115200 8N1：日志与终端
 * USART3 115200 8N1：RS485 Modbus 从站，DE = PB2（由 hal_uart 自动切换）
 */

#include "app_uart.h"

#include "common.h"
#include "hal_gpio.h"
#include "hal_uart.h"
#include "log.h"
#include "ros.h"

#include <string.h>

#define APP_UART1_BAUD      115200U
#define APP_RS485_ID        2U              /* 0=USART1 1=USART2 2=USART3 */
#define APP_RS485_BAUD      115200U
#define APP_RS485_DE_PIN    HAL_PIN(1, 2)   /* PB2：高=发送 */

static hal_uart_t s_console;
static hal_uart_t s_rs485;

static void app_uart_setup(hal_uart_t *handle, uint8_t instance, uint32_t baud,
                           bool de_enabled, uint16_t de_pin)
{
    hal_uart_config_t config;

    memset(&config, 0, sizeof(config));
    config.baudrate = baud;
    config.word_length = HAL_UART_WORD_8BIT;
    config.parity = HAL_UART_PARITY_NONE;
    config.stop_bits = HAL_UART_STOP_1;
    config.flow_control = HAL_UART_FLOW_NONE;
    config.mode = HAL_UART_MODE_TX_RX;
    config.oversampling = false;
    config.id = instance;
    config.de_enabled = de_enabled;
    config.de_pin = de_pin;
    config.de_active_high = 1U;

    (void)hal_uart_init(handle, &config);
}

void app_uart_init(void)
{
    app_uart_setup(&s_console, 0U, APP_UART1_BAUD, false, 0U);
    app_uart_setup(&s_rs485, APP_RS485_ID, APP_RS485_BAUD, true, APP_RS485_DE_PIN);

    ros_trace_set_output(&s_console, 0U);
    ros_trace_set_level(ROS_TRACE_LEVEL_CORE);

    if (s_rs485.base.state != HAL_STATE_READY) {
        LOG_WARN("uart", "rs485(usart3) init failed");
    }
}

hal_uart_t *app_uart_console(void)
{
    return &s_console;
}

hal_uart_t *app_uart_rs485(void)
{
    return &s_rs485;
}

/* 平台约定：stdout / roshell 使用 board_shell_uart() 返回的句柄 */
hal_uart_t *board_shell_uart(void)
{
    return &s_console;
}

/* 平台 main 在调度器启动前调用：先登记 trace 输出，初始化后自动生效 */
void board_trace_start(uint32_t baud)
{
    (void)baud;

    ros_trace_set_output(&s_console, 0U);
    ros_trace_set_level(ROS_TRACE_LEVEL_CORE);
}
