/*
 * modbus_server_default.c - 从站默认单例（配置 + UART + 单步 tick）
 *
 * init：读配置 -> 打开 UART 流 -> 创建实例（创建即进入运行态）；
 * tick：由调用方任务周期调用，内部走 modbus_server_tick()；
 * stop：销毁实例 -> 关闭 UART。
 */

#include "modbus_server_default.h"
#include "common.h"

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
} modbus_server_default_t;

static modbus_server_default_t s_default;

/* 读取配置并做取值钳制；无记录时使用字段表默认值
 * config_load 返回的配置块由 ros_mem 分配（或为 NULL），拷贝后必须释放；
 * 这里用 cc != &local 区分“来自堆”与“本地默认值”，避免误释放栈地址。
 * 钳制目的：配置文件可能来自旧版本或手工编辑，非法值回落默认以保证串口可用。 */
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
        free(cc);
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

/* 按配置打开串口并包装为字节流
 * 注意 cfg.uart 是 1 基串口号，而 hal_uart_config_t.id 是 0 基编号，
 * 这里做 -1 换算；失败返回 -1，由调用方映射为 MODBUS_ERR_TRANSPORT。 */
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

/*
 * 初始化默认单例：读配置 -> 打开 UART -> 创建绑定该 UART 的实例。
 * 已初始化时直接返回 0（幂等，便于多处调用）。
 * 创建后立即设置地址与帧间静默，实例创建即进入可服务状态。
 * 返回 0 / MODBUS_ERR_PARAM（配置加载失败） / MODBUS_ERR_TRANSPORT（串口）
 * / MODBUS_ERR_NO_MEMORY（实例分配失败，已回滚关闭串口）。
 * 需在 config_init 之后调用；非线程安全。
 */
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

    LOG_INFO("modbus", "server ready: uart%u addr=%u %lu %u%u%u",
          (unsigned)s_default.cfg.uart, (unsigned)s_default.cfg.address,
          (unsigned long)s_default.cfg.baudrate,
          (unsigned)s_default.cfg.word_length, (unsigned)s_default.cfg.parity,
          (unsigned)s_default.cfg.stop_bits);
    return 0;
}

/* 周期驱动一次收发；未初始化时为空操作，便于上层无条件调用
 * 内部走 modbus_server_tick()，本函数不阻塞（收字节用 NO_WAIT）。 */
void modbus_server_default_tick(void)
{
    if (s_default.srv == NULL) {
        return;
    }
    (void)modbus_server_tick(s_default.srv);
}

/*
 * 停止默认单例：先销毁实例再关闭 UART（顺序不能反，实例仍引用该流）。
 * 可重复调用；配置保留在静态区，可直接再次 init。
 */
void modbus_server_default_stop(void)
{
    if (s_default.srv != NULL) {
        modbus_server_destroy(s_default.srv);
        s_default.srv = NULL;
    }
    if (s_default.uart_ready) {
        uart_stream_close(&s_default.uart);
        s_default.uart_ready = false;
    }
}

/* stop + 清除配置就绪标志（配置内容仍在静态区，仅标记为失效） */
void modbus_server_default_deinit(void)
{
    modbus_server_default_stop();
    s_default.cfg_ready = false;
}

/* 实例存在即视为运行中（init 成功后到 stop 之前） */
bool modbus_server_default_running(void)
{
    return s_default.srv != NULL;
}

/* 返回最近一次成功 init 加载的配置指针；未初始化返回 NULL
 * 指针指向静态存储，调用方不得释放；deinit 后返回 NULL。 */
const modbus_server_cfg_t *modbus_server_default_config(void)
{
    return s_default.cfg_ready ? &s_default.cfg : NULL;
}

/* 返回默认实例指针（用于注册寄存器区间）；未初始化返回 NULL
 * 返回的指针在 stop 之前保持有效，stop 后即失效。 */
modbus_server_t *modbus_server_default_instance(void)
{
    return s_default.srv;
}
