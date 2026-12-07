/*
 * modbus_server_svc.c - 从站单例服务（配置 + UART + 接收任务）
 *
 * init：读配置 -> 打开 UART 流 -> 创建单例实例；
 * start：创建任务，任务内周期调用 modbus_server_tick()；
 * stop：停止任务 -> 销毁实例 -> 关闭 UART。
 */

#include "modbus_server.h"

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
} modbus_server_svc_t;

static modbus_server_svc_t s_svc;

/* 读取配置并做取值钳制；无记录时使用字段表默认值 */
static int svc_load_config(void)
{
    modbus_server_cfg_t local;
    modbus_server_cfg_t *cc =
        (modbus_server_cfg_t *)config_load(MODBUS_SERVER_CFG_KEY);

    if (cc == NULL) {
        memset(&local, 0, sizeof(local));
        STRUCT_DEFAULTS(modbus_server_cfg_t, &local);
        cc = &local;
    }
    s_svc.cfg = *cc;
    if (cc != &local) {
        ros_mem_free(cc);
    }

    if (s_svc.cfg.baudrate == 0U) {
        s_svc.cfg.baudrate = 9600U;
    }
    if (s_svc.cfg.parity > MODBUS_SERVER_PARITY_ODD) {
        s_svc.cfg.parity = MODBUS_SERVER_PARITY_NONE;
    }
    if (s_svc.cfg.word_length != MODBUS_SERVER_WORDLEN_9) {
        s_svc.cfg.word_length = MODBUS_SERVER_WORDLEN_8;
    }
    if (s_svc.cfg.stop_bits != MODBUS_SERVER_STOP_2) {
        s_svc.cfg.stop_bits = MODBUS_SERVER_STOP_1;
    }
    if (s_svc.cfg.address > MODBUS_SERVER_ADDR_MAX) {
        s_svc.cfg.address = MODBUS_SERVER_ADDR_MIN;
    }
    if (s_svc.cfg.timeout_ms == 0U) {
        s_svc.cfg.timeout_ms = 500U;
    }
    if (s_svc.cfg.silent_ms == 0U) {
        s_svc.cfg.silent_ms = MODBUS_RTU_GAP_MS;
    }

    s_svc.cfg_ready = true;
    return 0;
}

/* 按配置打开串口并包装为字节流 */
static int svc_open_uart(void)
{
    hal_uart_config_t hw;

    memset(&hw, 0, sizeof(hw));
    hw.id = s_svc.cfg.uart;
    hw.baudrate = s_svc.cfg.baudrate;
    hw.word_length = (s_svc.cfg.word_length == MODBUS_SERVER_WORDLEN_9)
                         ? HAL_UART_WORD_9BIT
                         : HAL_UART_WORD_8BIT;
    hw.parity = (s_svc.cfg.parity == MODBUS_SERVER_PARITY_EVEN)
                    ? HAL_UART_PARITY_EVEN
                    : ((s_svc.cfg.parity == MODBUS_SERVER_PARITY_ODD)
                           ? HAL_UART_PARITY_ODD
                           : HAL_UART_PARITY_NONE);
    hw.stop_bits = (s_svc.cfg.stop_bits == MODBUS_SERVER_STOP_2)
                       ? HAL_UART_STOP_2
                       : HAL_UART_STOP_1;
    hw.flow_control = HAL_UART_FLOW_NONE;
    hw.mode = HAL_UART_MODE_TX_RX;

    if (uart_stream_open(&s_svc.uart, &hw, s_svc.cfg.timeout_ms) != 0) {
        return -1;
    }
    s_svc.uart_ready = true;
    return 0;
}

/* 接收任务：tick 内完成拼包/拆包/处理/回复 */
static void svc_task(void *arg)
{
    (void)arg;
    while (!s_svc.stop) {
        (void)modbus_server_tick(s_svc.srv);
        ros_sleep_ms(1U);
    }
    ros_task_exit();
}

int modbus_server_init(void)
{
    if (s_svc.srv != NULL) {
        return 0;                           /* 已初始化 */
    }
    if (svc_load_config() != 0) {
        return MODBUS_ERR_PARAM;
    }
    if (svc_open_uart() != 0) {
        return MODBUS_ERR_TRANSPORT;
    }

    s_svc.srv = modbus_server_create((stream_t *)&s_svc.uart);
    if (s_svc.srv == NULL) {
        uart_stream_close(&s_svc.uart);
        s_svc.uart_ready = false;
        return MODBUS_ERR_NO_MEMORY;
    }
    modbus_server_set_address(s_svc.srv, s_svc.cfg.address);
    s_svc.srv->gap_ms = s_svc.cfg.silent_ms;

    LOG_I("modbus", "server ready: uart%u addr=%u %lu%u%u%u",
          (unsigned)s_svc.cfg.uart, (unsigned)s_svc.cfg.address,
          (unsigned long)s_svc.cfg.baudrate, (unsigned)s_svc.cfg.word_length,
          (unsigned)s_svc.cfg.parity, (unsigned)s_svc.cfg.stop_bits);
    return 0;
}

int modbus_server_start(void)
{
    if (s_svc.srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    if (s_svc.task != NULL) {
        return 0;                           /* 已在运行 */
    }
    s_svc.stop = false;
    s_svc.task = ros_task_create_dynamic("modbus-srv", MODBUS_SERVER_TASK_PRIO,
                                         svc_task, NULL,
                                         MODBUS_SERVER_TASK_STACK);
    if (s_svc.task == NULL) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

void modbus_server_stop(void)
{
    uint32_t i;

    if (s_svc.task != NULL) {
        s_svc.stop = true;
        for (i = 0U; i < 100U; i++) {
            if (s_svc.task->state == ROS_TASK_TERMINATED) {
                break;
            }
            ros_sleep_ms(5U);
        }
        if (ros_task_destroy(s_svc.task) != ROS_OK) {
            LOG_E("modbus", "server task stop failed");
            return;                         /* 保留实例与串口，稍后重试 */
        }
        s_svc.task = NULL;
    }
    if (s_svc.srv != NULL) {
        modbus_server_destroy(s_svc.srv);
        s_svc.srv = NULL;
    }
    if (s_svc.uart_ready) {
        uart_stream_close(&s_svc.uart);
        s_svc.uart_ready = false;
    }
}

void modbus_server_deinit(void)
{
    modbus_server_stop();
    s_svc.cfg_ready = false;
}

bool modbus_server_running(void)
{
    return (s_svc.task != NULL);
}

const modbus_server_cfg_t *modbus_server_config(void)
{
    return s_svc.cfg_ready ? &s_svc.cfg : NULL;
}

modbus_server_t *modbus_server_instance(void)
{
    return s_svc.srv;
}
