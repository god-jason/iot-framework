/*
 * modbus_server_default.c - 从站默认单例（配置 + UART + 接收任务）
 *
 * init：读配置 -> 打开 UART 流 -> 创建实例；
 * start：创建任务，任务内周期调用 modbus_server_tick()；
 * stop：停止任务 -> 销毁实例 -> 关闭 UART。
 */

#include "modbus_server_default.h"

#include "config.h"
#include "hal_uart.h"
#include "log.h"
#include "ros.h"
#include "uart_stream.h"

#include <string.h>

typedef struct {
    modbus_server_cfg_t cfg;
    bool cfg_ready;

    uart_stream_t uart;
    bool uart_ready;

    modbus_server_t *srv;
    ros_task_t *task;
    volatile bool stop;
} modbus_server_default_t;

static modbus_server_default_t s_default;

/* 读取配置并做取值钳制；无记录时使用字段表默认值 */
static int default_load_config(void)
{
    modbus_server_cfg_t local;
    modbus_server_cfg_t *cc =
        (modbus_server_cfg_t *)config_load(MODBUS_SERVER_CFG_KEY);

    if (cc == NULL) {
        memset(&local, 0, sizeof(local));
        STRUCT_DEFAULTS(modbus_server_cfg_t, &local);
        cc = &local;
    }
    s_default.cfg = *cc;
    if (cc != &local) {
        ros_mem_free(cc);
    }

    if (s_default.cfg.baudrate == 0U) {
        s_default.cfg.baudrate = 9600U;
    }
    if (s_default.cfg.parity > MODBUS_SERVER_PARITY_ODD) {
        s_default.cfg.parity = MODBUS_SERVER_PARITY_NONE;
    }
    if (s_default.cfg.word_length != MODBUS_SERVER_WORDLEN_9) {
        s_default.cfg.word_length = MODBUS_SERVER_WORDLEN_8;
    }
    if (s_default.cfg.stop_bits != MODBUS_SERVER_STOP_2) {
        s_default.cfg.stop_bits = MODBUS_SERVER_STOP_1;
    }
    if (s_default.cfg.uart < MODBUS_SERVER_UART_MIN ||
        s_default.cfg.uart > MODBUS_SERVER_UART_MAX) {
        s_default.cfg.uart = MODBUS_SERVER_UART_DEFAULT;
    }
    if (s_default.cfg.address > MODBUS_SERVER_ADDR_MAX) {
        s_default.cfg.address = MODBUS_SERVER_ADDR_MIN;
    }
    if (s_default.cfg.timeout_ms == 0U) {
        s_default.cfg.timeout_ms = 500U;
    }
    if (s_default.cfg.silent_ms == 0U) {
        s_default.cfg.silent_ms = MODBUS_RTU_GAP_MS;
    }

    s_default.cfg_ready = true;
    return 0;
}

/* 按配置打开串口并包装为字节流 */
static int default_open_uart(void)
{
    hal_uart_config_t hw;

    memset(&hw, 0, sizeof(hw));
    /* cfg.uart 为 1 基串口号，hal_uart_config_t.id 为 0 基编号 */
    hw.id = (uint8_t)(s_default.cfg.uart - 1U);
    hw.baudrate = s_default.cfg.baudrate;
    hw.word_length = (s_default.cfg.word_length == MODBUS_SERVER_WORDLEN_9)
                         ? HAL_UART_WORD_9BIT : HAL_UART_WORD_8BIT;
    hw.parity = (s_default.cfg.parity == MODBUS_SERVER_PARITY_EVEN)
                    ? HAL_UART_PARITY_EVEN
                    : ((s_default.cfg.parity == MODBUS_SERVER_PARITY_ODD)
                           ? HAL_UART_PARITY_ODD : HAL_UART_PARITY_NONE);
    hw.stop_bits = (s_default.cfg.stop_bits == MODBUS_SERVER_STOP_2)
                       ? HAL_UART_STOP_2 : HAL_UART_STOP_1;
    hw.flow_control = HAL_UART_FLOW_NONE;
    hw.mode = HAL_UART_MODE_TX_RX;

    if (uart_stream_open(&s_default.uart, &hw, s_default.cfg.timeout_ms) != 0) {
        return -1;
    }
    s_default.uart_ready = true;
    return 0;
}

/* 接收任务：tick 内完成拼包/拆包/处理/回复 */
static void default_task(void *arg)
{
    (void)arg;
    while (!s_default.stop) {
        (void)modbus_server_tick(s_default.srv);
        ros_sleep_ms(1U);
    }
    ros_task_exit();
}

int modbus_server_default_init(void)
{
    if (s_default.srv != NULL) {
        return 0;                           /* 已初始化 */
    }
    if (default_load_config() != 0) {
        return MODBUS_ERR_PARAM;
    }
    if (default_open_uart() != 0) {
        return MODBUS_ERR_TRANSPORT;
    }

    s_default.srv = modbus_server_create((stream_t *)&s_default.uart);
    if (s_default.srv == NULL) {
        uart_stream_close(&s_default.uart);
        s_default.uart_ready = false;
        return MODBUS_ERR_NO_MEMORY;
    }
    modbus_server_set_address(s_default.srv, s_default.cfg.address);
    s_default.srv->gap_ms = s_default.cfg.silent_ms;

    LOG_I("modbus", "server ready: uart%u addr=%u %lu %u%u%u",
          (unsigned)s_default.cfg.uart, (unsigned)s_default.cfg.address,
          (unsigned long)s_default.cfg.baudrate,
          (unsigned)s_default.cfg.word_length, (unsigned)s_default.cfg.parity,
          (unsigned)s_default.cfg.stop_bits);
    return 0;
}

int modbus_server_default_start(void)
{
    if (s_default.srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    if (s_default.task != NULL) {
        return 0;                           /* 已在运行 */
    }
    s_default.stop = false;
    s_default.task = ros_task_create_dynamic("modbus-srv", MODBUS_SERVER_TASK_PRIO,
                                             default_task, NULL,
                                             MODBUS_SERVER_TASK_STACK);
    if (s_default.task == NULL) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

void modbus_server_default_stop(void)
{
    uint32_t i;

    if (s_default.task != NULL) {
        s_default.stop = true;
        for (i = 0U; i < 100U; i++) {
            if (s_default.task->state == ROS_TASK_TERMINATED) {
                break;
            }
            ros_sleep_ms(5U);
        }
        if (ros_task_destroy(s_default.task) != ROS_OK) {
            LOG_E("modbus", "server task stop failed");
            return;                         /* 保留实例与串口，稍后重试 */
        }
        s_default.task = NULL;
    }
    if (s_default.srv != NULL) {
        modbus_server_destroy(s_default.srv);
        s_default.srv = NULL;
    }
    if (s_default.uart_ready) {
        uart_stream_close(&s_default.uart);
        s_default.uart_ready = false;
    }
}

void modbus_server_default_deinit(void)
{
    modbus_server_default_stop();
    s_default.cfg_ready = false;
}

bool modbus_server_default_running(void)
{
    return (s_default.task != NULL);
}

const modbus_server_cfg_t *modbus_server_default_config(void)
{
    return s_default.cfg_ready ? &s_default.cfg : NULL;
}

modbus_server_t *modbus_server_default_instance(void)
{
    return s_default.srv;
}
