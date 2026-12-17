/*
 * app_uart.c - STM32F103CBT6 应用串口初始化
 *
 * 通过平台 HAL（src/platforms/stm32f1/hal_uart.c）初始化串口：
 *   UART1(PA9/PA10) ：115200 8N1，Modbus RTU 从站 + 日志；
 *   UART2(PA2/PA3)  ：115200 8N1，ML307 4G 模组；
 *   USART3(PB10/PB11)：115200 8N1，RS485 收发测试（方向脚 DE=PB2）。
 *
 * 板级不再初始化串口；本文件同时提供 board_shell_uart() 与
 * board_trace_start() 两个板级钩子，分别用于 stdout/shell 与 trace。
 */

#include "app_uart.h"

#include "ros.h"
#include "log.h"
#include "hal_gpio.h"
#include "hal_uart.h"

#include <string.h>

#define APP_UART1_BAUD   115200U
#define APP_UART2_BAUD   115200U

static hal_uart_t s_console;
static hal_uart_t s_ml307;

/* instance：0 = USART1，1 = USART2，2 = USART3 …
 * de_enabled / de_pin：RS485 方向控制（由 hal_uart 在收发时自动切换） */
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
    app_uart_setup(&s_ml307, 1U, APP_UART2_BAUD, false, 0U);

    ros_trace_set_output(&s_console, 0U);
    ros_trace_set_level(ROS_TRACE_LEVEL_CORE);
}

hal_uart_t *app_uart_console(void)
{
    return &s_console;
}

hal_uart_t *app_uart_ml307(void)
{
    return &s_ml307;
}

/* 平台约定：stdout / roshell 使用 board_shell_uart() 返回的句柄 */
hal_uart_t *board_shell_uart(void)
{
    return &s_console;
}

/*
 * 平台 main 在调度器启动前调用，此时 UART 尚未初始化：
 * 仅注册 trace 输出句柄，初始化完成后日志自动生效。
 */
void board_trace_start(uint32_t baud)
{
    (void)baud;

    ros_trace_set_output(&s_console, 0U);
    ros_trace_set_level(ROS_TRACE_LEVEL_CORE);
}

/* ==========================================================================
 * RS485 收发测试：USART3（PB10/PB11）+ 方向脚 DE=PB2
 * ========================================================================== */

#define APP_RS485_ID        2U                  /* 0=USART1 1=USART2 2=USART3 3=UART4 */
#define APP_RS485_BAUD      115200U
#define APP_RS485_DE_PIN    HAL_PIN(1, 2)       /* PB2：RS485 收发方向（高=发送） */
#define APP_RS485_STACK     1024U

static hal_uart_t s_rs485;
static ros_task_t s_rs485_task;
static uint8_t    s_rs485_stack[APP_RS485_STACK];

/* 方向脚由 hal_uart 在发送前后自动切换，这里只管收发数据 */
static int rs485_send(const uint8_t *data, size_t len)
{
    return hal_uart_transmit(&s_rs485, data, len, 100U);
}

static void rs485_entry(void *arg)
{
    static const char hello[] = "RS485 UART3 echo ready\r\n";
    uint8_t buf[128];
    size_t  len = 0U;
    uint32_t idle = 0U;
    int n;

    (void)arg;

    (void)rs485_send((const uint8_t *)hello, sizeof(hello) - 1U);

    for (;;) {
        n = hal_uart_receive(&s_rs485, buf + len, sizeof(buf) - len, HAL_TIMEOUT_NONE);
        if (n > 0) {
            len += (size_t)n;
            idle = 0U;
            if (len >= sizeof(buf)) {
                (void)rs485_send(buf, len);         /* 缓冲满：立即回发 */
                len = 0U;
            }
        } else if (len > 0U) {
            /* 半双工必须等对端彻底松手再驱动总线：连续 15ms 无新字节才回发 */
            if (++idle >= 3U) {
                (void)rs485_send(buf, len);
                len = 0U;
                idle = 0U;
            }
        }
        ros_sleep_ms(5U);
    }
}

void app_uart_rs485_test_init(void)
{
    /* 方向脚由 hal_uart_init 一并配置：初始为接收态，发送前自动切到发送态 */
    app_uart_setup(&s_rs485, APP_RS485_ID, APP_RS485_BAUD, true, APP_RS485_DE_PIN);
    if (s_rs485.base.state != HAL_STATE_READY) {
        LOG_WARN("rs485", "uart3 init failed");
        return;
    }

    (void)ros_task_create(&s_rs485_task, "rs485", 3U, rs485_entry, NULL,
                          s_rs485_stack, sizeof(s_rs485_stack));
}
