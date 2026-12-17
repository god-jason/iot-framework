/*
 * app_uart.c - 串口初始化（控制台 / 4G 模组 / 双路 RS485）
 *
 * USART1 115200 8N1：日志与终端
 * USART2 115200 8N1：ML307 模组，复位脚 PA11（高=工作）
 * UART4  从配置    ：RS485-1，DE = PA1
 * USART3 从配置    ：RS485-2，DE = PB2（Modbus 从站）
 */

#include "app_uart.h"

#include "common.h"
#include "hal_gpio.h"
#include "hal_uart.h"
#include "log.h"
#include "ros.h"

#include <string.h>

#define APP_UART1_BAUD      115200U
#define APP_UART2_BAUD      115200U

#define APP_RS485_1_ID      3U              /* 0=USART1 1=USART2 2=USART3 3=UART4 */
#define APP_RS485_1_DE_PIN  HAL_PIN(0, 1)   /* PA1 */
#define APP_RS485_2_ID      2U
#define APP_RS485_2_DE_PIN  HAL_PIN(1, 2)   /* PB2 */

#define APP_ML307_RST_PIN   HAL_PIN(0, 11)  /* PA11，低电平复位 */

static const uint32_t s_baud_table[APP_UART_BAUD_COUNT] = {
    4800U, 9600U, 19200U, 38400U, 57600U, 115200U
};

static hal_uart_t s_console;
static hal_uart_t s_ml307;
static hal_uart_t s_rs485_1;
static hal_uart_t s_rs485_2;

/* 两路 RS485 的当前通讯参数（重配置时使用） */
static uint32_t s_rs485_baud = 115200U;
static uint8_t  s_rs485_parity;         /* 0 无 / 1 偶 / 2 奇 */

static hal_uart_parity_e app_uart_parity(uint8_t parity)
{
    switch (parity) {
    case 1U: return HAL_UART_PARITY_EVEN;
    case 2U: return HAL_UART_PARITY_ODD;
    default: return HAL_UART_PARITY_NONE;
    }
}

static void app_uart_setup(hal_uart_t *handle, uint8_t instance, uint32_t baud,
                           uint8_t parity, bool de_enabled, uint16_t de_pin)
{
    hal_uart_config_t config;

    memset(&config, 0, sizeof(config));
    config.baudrate = baud;
    config.word_length = HAL_UART_WORD_8BIT;
    config.parity = app_uart_parity(parity);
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
    app_uart_setup(&s_console, 0U, APP_UART1_BAUD, 0U, false, 0U);
    app_uart_setup(&s_ml307, 1U, APP_UART2_BAUD, 0U, false, 0U);

    s_rs485_baud = 115200U;
    s_rs485_parity = 0U;
    app_uart_setup(&s_rs485_1, APP_RS485_1_ID, s_rs485_baud, s_rs485_parity,
                   true, APP_RS485_1_DE_PIN);
    app_uart_setup(&s_rs485_2, APP_RS485_2_ID, s_rs485_baud, s_rs485_parity,
                   true, APP_RS485_2_DE_PIN);

    /* ML307 复位脚：推挽输出，默认高（不复位） */
    {
        hal_gpio_config_t cfg;

        cfg.mode = HAL_GPIO_MODE_OUTPUT;
        cfg.output = HAL_GPIO_OUTPUT_PP;
        cfg.pull = HAL_GPIO_NOPULL;
        cfg.speed = HAL_GPIO_SPEED_LOW;
        cfg.alternate = 0U;
        cfg.initial_level = HAL_GPIO_HIGH;
        (void)hal_gpio_init(APP_ML307_RST_PIN, &cfg);
    }

    ros_trace_set_output(&s_console, 0U);
    ros_trace_set_level(ROS_TRACE_LEVEL_CORE);

    if (s_rs485_2.base.state != HAL_STATE_READY) {
        LOG_WARN("uart", "rs485-2(usart3) init failed");
    }
    if (s_rs485_1.base.state != HAL_STATE_READY) {
        LOG_WARN("uart", "rs485-1(uart4) init failed");
    }
}

hal_uart_t *app_uart_console(void)
{
    return &s_console;
}

hal_uart_t *app_uart_ml307(void)
{
    return &s_ml307;
}

hal_uart_t *app_uart_rs485_1(void)
{
    return &s_rs485_1;
}

hal_uart_t *app_uart_rs485_2(void)
{
    return &s_rs485_2;
}

void app_uart_ml307_reset(bool assert)
{
    (void)hal_gpio_write(APP_ML307_RST_PIN, assert ? HAL_GPIO_LOW : HAL_GPIO_HIGH);
}

int app_uart_reconfigure(uint32_t baudrate, uint8_t parity)
{
    if ((baudrate == 0U) || (parity > 2U)) {
        return -1;
    }
    if ((baudrate == s_rs485_baud) && (parity == s_rs485_parity)) {
        return 0;
    }

    s_rs485_baud = baudrate;
    s_rs485_parity = parity;

    (void)hal_uart_deinit(&s_rs485_1);
    (void)hal_uart_deinit(&s_rs485_2);
    app_uart_setup(&s_rs485_1, APP_RS485_1_ID, s_rs485_baud, s_rs485_parity,
                   true, APP_RS485_1_DE_PIN);
    app_uart_setup(&s_rs485_2, APP_RS485_2_ID, s_rs485_baud, s_rs485_parity,
                   true, APP_RS485_2_DE_PIN);

    LOG_INFO("uart", "rs485 %u bps parity=%u", (unsigned)baudrate,
             (unsigned)parity);
    return 0;
}

uint32_t app_uart_baud_at(uint8_t index)
{
    if (index >= APP_UART_BAUD_COUNT) {
        index = APP_UART_BAUD_COUNT - 1U;
    }
    return s_baud_table[index];
}

uint8_t app_uart_baud_index(uint32_t baudrate)
{
    uint8_t i;

    for (i = 0U; i < APP_UART_BAUD_COUNT; i++) {
        if (s_baud_table[i] == baudrate) {
            return i;
        }
    }
    return (uint8_t)(APP_UART_BAUD_COUNT - 1U);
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
