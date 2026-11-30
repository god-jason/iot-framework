/*
 * app_modbus.c - STM32F103CBT6 Modbus RTU 从站
 *
 * 数据通路：UART1 轮询收字节 -> 按 3.5 字符静默判帧 -> modbus_slave_process
 *           -> UART1 发送响应。
 *
 * 寄存器映射见 app_modbus.h；读写回调直接访问 app_config 中的
 * master_cfg_t / modbus_cfg_t，写入后立即保存到 KV。
 *
 * 说明：
 *   - 本固件 UART1 同时是日志口，日志与 Modbus 响应可能互相干扰；
 *     正式产品建议把日志换到 UART2 或关闭 trace。
 *   - 从站地址写入后立即生效；波特率/校验/停止位字段只保存，重启后生效。
 */

#include "app_modbus.h"

#include "app_config.h"
#include "app_uart.h"
#include "hal_def.h"
#include "hal_uart.h"
#include "log.h"
#include "modbus.h"
#include "ros.h"

#include <stddef.h>
#include <string.h>

/* ---------------- 寄存器地址表 ---------------- */

#define MB_REG_VERSION          0x0000U
#define MB_REG_SLAVE_ADDR       0x0001U
#define MB_REG_BAUDRATE         0x0002U
#define MB_REG_PARITY           0x0003U
#define MB_REG_STOP_BITS        0x0004U

#define MB_REG_MASTER_PORT      0x0010U
#define MB_REG_MASTER_KEEPALIVE 0x0011U
#define MB_REG_MASTER_CLEAN     0x0012U

#define MB_REG_MASTER_HOST      0x0020U
#define MB_REG_DEVICE_ID        0x0040U
#define MB_REG_MODEL_ID         0x0060U
#define MB_REG_MODEL_SECRET     0x0080U
#define MB_REG_END              0x0090U

#define MB_HOST_REGS            (sizeof(((master_cfg_t *)0)->host) / 2U)
#define MB_DEVICE_ID_REGS       (sizeof(((master_cfg_t *)0)->device_id) / 2U)
#define MB_MODEL_ID_REGS        (sizeof(((master_cfg_t *)0)->model_id) / 2U)
#define MB_SECRET_REGS          (sizeof(((master_cfg_t *)0)->model_secret) / 2U)

/* 协议版本：高字节主版本，低字节次版本 */
#define MB_PROTO_VERSION        0x0100U

/* RTU 帧间隔：9600bps 下 3.5 字符约 4ms，取 5ms */
#define MB_FRAME_GAP_MS         5U
#define MB_RX_MAX               256U
#define MB_TASK_STACK           1280U
#define MB_TASK_PRIO            3U

/* ---------------- 内部状态 ---------------- */

static uint8_t s_slave_addr = 1U;
static hal_uart_t *s_uart;
static ros_task_t s_task;
static uint8_t s_stack[MB_TASK_STACK];
static uint8_t s_rx[MB_RX_MAX];
static uint8_t s_tx[MODBUS_TCP_MAX_ADU];

/* ---------------- 字符串 <-> 寄存器 ---------------- */

/* 读取第 idx 个寄存器（2 字符，高字节在前），超出容量或遇到 '\0' 补 0 */
static uint16_t str_reg_get(const char *s, uint16_t cap, uint16_t idx)
{
    uint16_t off = (uint16_t)(idx * 2U);
    uint8_t hi = 0U;
    uint8_t lo = 0U;

    if (off < cap) {
        hi = (uint8_t)s[off];
    }
    if ((uint16_t)(off + 1U) < cap && hi != 0U) {
        lo = (uint8_t)s[off + 1U];
    }
    return (uint16_t)(((uint16_t)hi << 8) | lo);
}

/*
 * 写入第 idx 个寄存器：
 *   - 高位为 0 视为字符串结束，剩余内容清零；
 *   - 低位为 0 同样清零后续；
 *   - 最后强制补 '\0'，保证定长数组始终可当字符串使用。
 */
static void str_reg_put(char *s, uint16_t cap, uint16_t idx, uint16_t value)
{
    uint16_t off = (uint16_t)(idx * 2U);
    uint16_t i;

    if (off >= cap) {
        return;
    }
    s[off] = (char)(value >> 8);
    if (s[off] == '\0') {
        for (i = off; i < cap; i++) {
            s[i] = '\0';
        }
        return;
    }
    if ((uint16_t)(off + 1U) < cap) {
        s[off + 1U] = (char)(value & 0xFFU);
        if (s[off + 1U] == '\0') {
            for (i = (uint16_t)(off + 1U); i < cap; i++) {
                s[i] = '\0';
            }
        }
    }
    s[cap - 1U] = '\0';
}

/* ---------------- 寄存器读 ---------------- */

static uint16_t mb_reg_read(uint16_t reg)
{
    const master_cfg_t *m = app_config_master();
    const modbus_cfg_t *mb = app_config_modbus();

    if (reg == MB_REG_VERSION) {
        return MB_PROTO_VERSION;
    }
    if (reg == MB_REG_SLAVE_ADDR) {
        return mb->address;
    }
    if (reg == MB_REG_BAUDRATE) {
        return (uint16_t)mb->baudrate;
    }
    if (reg == MB_REG_PARITY) {
        return mb->parity;
    }
    if (reg == MB_REG_STOP_BITS) {
        return mb->stop_bits;
    }
    if (reg == MB_REG_MASTER_PORT) {
        return m->port;
    }
    if (reg == MB_REG_MASTER_KEEPALIVE) {
        return m->keepalive_s;
    }
    if (reg == MB_REG_MASTER_CLEAN) {
        return m->clean_session ? 1U : 0U;
    }
    if (reg >= MB_REG_MASTER_HOST && reg < (MB_REG_MASTER_HOST + MB_HOST_REGS)) {
        return str_reg_get(m->host, (uint16_t)sizeof(m->host),
                           (uint16_t)(reg - MB_REG_MASTER_HOST));
    }
    if (reg >= MB_REG_DEVICE_ID && reg < (MB_REG_DEVICE_ID + MB_DEVICE_ID_REGS)) {
        return str_reg_get(m->device_id, (uint16_t)sizeof(m->device_id),
                           (uint16_t)(reg - MB_REG_DEVICE_ID));
    }
    if (reg >= MB_REG_MODEL_ID && reg < (MB_REG_MODEL_ID + MB_MODEL_ID_REGS)) {
        return str_reg_get(m->model_id, (uint16_t)sizeof(m->model_id),
                           (uint16_t)(reg - MB_REG_MODEL_ID));
    }
    if (reg >= MB_REG_MODEL_SECRET &&
        reg < (MB_REG_MODEL_SECRET + MB_SECRET_REGS)) {
        return str_reg_get(m->model_secret, (uint16_t)sizeof(m->model_secret),
                           (uint16_t)(reg - MB_REG_MODEL_SECRET));
    }
    return 0U;
}

/* FC03：读保持寄存器，越界返回 -1（从站回异常 04） */
static int mb_read_regs(uint16_t addr, uint16_t qty, uint16_t *regs, void *user)
{
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > MB_REG_END) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        regs[i] = mb_reg_read((uint16_t)(addr + i));
    }
    return 0;
}

/* 写值合法性检查（先整体校验，避免部分写入后返回异常） */
static int mb_reg_check(uint16_t reg, uint16_t value)
{
    if (reg == MB_REG_SLAVE_ADDR) {
        return (value >= 1U && value <= 247U) ? 0 : -1;
    }
    if (reg == MB_REG_BAUDRATE) {
        return (value != 0U) ? 0 : -1;
    }
    if (reg == MB_REG_PARITY) {
        return (value <= 2U) ? 0 : -1;
    }
    if (reg == MB_REG_STOP_BITS) {
        return (value <= 1U) ? 0 : -1;
    }
    if (reg == MB_REG_MASTER_CLEAN) {
        return (value <= 1U) ? 0 : -1;
    }
    return 0;
}

/* FC06 / FC10：写寄存器，返回本次是否改了 master / modbus 配置 */
static void mb_reg_apply(uint16_t reg, uint16_t value, uint8_t *master_dirty,
                         uint8_t *modbus_dirty)
{
    master_cfg_t *m = app_config_master_mut();
    modbus_cfg_t *mb = app_config_modbus_mut();

    if (reg == MB_REG_SLAVE_ADDR) {
        mb->address = (uint8_t)value;
        s_slave_addr = (uint8_t)value;
        *modbus_dirty = 1U;
    } else if (reg == MB_REG_BAUDRATE) {
        mb->baudrate = value;
        *modbus_dirty = 1U;
    } else if (reg == MB_REG_PARITY) {
        mb->parity = (uint8_t)value;
        *modbus_dirty = 1U;
    } else if (reg == MB_REG_STOP_BITS) {
        mb->stop_bits = (uint8_t)value;
        *modbus_dirty = 1U;
    } else if (reg == MB_REG_MASTER_PORT) {
        m->port = value;
        *master_dirty = 1U;
    } else if (reg == MB_REG_MASTER_KEEPALIVE) {
        m->keepalive_s = value;
        *master_dirty = 1U;
    } else if (reg == MB_REG_MASTER_CLEAN) {
        m->clean_session = (value != 0U);
        *master_dirty = 1U;
    } else if (reg >= MB_REG_MASTER_HOST &&
               reg < (MB_REG_MASTER_HOST + MB_HOST_REGS)) {
        str_reg_put(m->host, (uint16_t)sizeof(m->host),
                    (uint16_t)(reg - MB_REG_MASTER_HOST), value);
        *master_dirty = 1U;
    } else if (reg >= MB_REG_DEVICE_ID &&
               reg < (MB_REG_DEVICE_ID + MB_DEVICE_ID_REGS)) {
        str_reg_put(m->device_id, (uint16_t)sizeof(m->device_id),
                    (uint16_t)(reg - MB_REG_DEVICE_ID), value);
        *master_dirty = 1U;
    } else if (reg >= MB_REG_MODEL_ID &&
               reg < (MB_REG_MODEL_ID + MB_MODEL_ID_REGS)) {
        str_reg_put(m->model_id, (uint16_t)sizeof(m->model_id),
                    (uint16_t)(reg - MB_REG_MODEL_ID), value);
        *master_dirty = 1U;
    } else if (reg >= MB_REG_MODEL_SECRET &&
               reg < (MB_REG_MODEL_SECRET + MB_SECRET_REGS)) {
        str_reg_put(m->model_secret, (uint16_t)sizeof(m->model_secret),
                    (uint16_t)(reg - MB_REG_MODEL_SECRET), value);
        *master_dirty = 1U;
    }
}

static int mb_write_regs(uint16_t addr, const uint16_t *regs, uint16_t qty,
                         void *user)
{
    uint8_t master_dirty = 0U;
    uint8_t modbus_dirty = 0U;
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > MB_REG_END) {
        return -1;
    }

    /* 先校验全部值，任何一项非法都不写入 */
    for (i = 0U; i < qty; i++) {
        if (mb_reg_check((uint16_t)(addr + i), regs[i]) != 0) {
            return -1;
        }
    }
    for (i = 0U; i < qty; i++) {
        mb_reg_apply((uint16_t)(addr + i), regs[i], &master_dirty,
                     &modbus_dirty);
    }

    if (master_dirty != 0U) {
        (void)app_config_save_master();
    }
    if (modbus_dirty != 0U) {
        (void)app_config_save_modbus();
    }
    return 0;
}

static const modbus_slave_if_t s_slave_if = {
    .read_holding = mb_read_regs,
    .write_regs = mb_write_regs,
    .user = NULL
};

/* ---------------- 接收任务 ---------------- */

static void modbus_handle_frame(uint32_t len)
{
    uint32_t out_len = 0U;
    int rc;

    rc = modbus_slave_process(MODBUS_RTU, s_slave_addr, &s_slave_if,
                              s_rx, len, s_tx, sizeof(s_tx), &out_len);
    if (rc == 0 && out_len > 0U) {
        (void)hal_uart_transmit(s_uart, s_tx, (size_t)out_len, 1000U);
    }
}

static void modbus_task(void *arg)
{
    hal_uart_t *uart = (hal_uart_t *)arg;
    uint32_t len = 0U;
    uint32_t last_ms = 0U;

    for (;;) {
        uint8_t ch;
        bool got = false;

        while (hal_uart_receive(uart, &ch, 1U, 0U) == HAL_OK) {
            got = true;
            if (len < MB_RX_MAX) {
                s_rx[len++] = ch;
            } else {
                /* 超长帧：丢弃当前内容，重新开始组帧 */
                len = 0U;
                s_rx[len++] = ch;
            }
            last_ms = ros_tick_get();
        }

        if (len > 0U && (ros_tick_get() - last_ms) >= MB_FRAME_GAP_MS) {
            modbus_handle_frame(len);
            len = 0U;
        }

        if (!got) {
            ros_sleep_ms(1U);
        }
    }
}

void app_modbus_init(void)
{
    const modbus_cfg_t *cfg = app_config_modbus();

    if (cfg != NULL && cfg->address >= 1U && cfg->address <= 247U) {
        s_slave_addr = cfg->address;
    } else {
        s_slave_addr = 1U;
    }
    s_uart = app_uart_console();
    (void)modbus_init();

    (void)ros_task_create(&s_task, "modbus", MB_TASK_PRIO, modbus_task,
                          s_uart, s_stack, sizeof(s_stack));
    LOG_I("modbus", "slave addr=%u uart1 9600 8N1", (unsigned)s_slave_addr);
}
