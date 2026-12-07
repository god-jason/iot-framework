/*
 * app_modbus.c - STM32F103CBT6 Modbus RTU 从站
 *
 * 数据通路：UART1 轮询收字节 -> 按 3.5 字符静默判帧 -> modbus_server_process
 *           -> UART1 发送响应。
 *
 * 寄存器映射由 src/config 的注册表决定：按 config_item_t 的
 * register_address + size 命中配置项，读写其结构体内存的原始字节，
 * 写入后整体保存到 KV。
 *
 * 说明：
 *   - 本固件 UART1 同时是日志口，日志与 Modbus 响应可能互相干扰；
 *     正式产品建议把日志换到 UART2 或关闭 trace。
 *   - 从站地址写入后立即生效；波特率/校验/停止位字段只保存，重启后生效。
 */

#include "app_modbus.h"

#include "app_config.h"
#include "app_uart.h"
#include "config.h"
#include "hal_def.h"
#include "hal_uart.h"
#include "log.h"
#include "modbus.h"
#include "ros.h"
#include "ros_mem.h"

#include <stddef.h>
#include <string.h>

/* ---------------- 配置寄存器映射 ---------------- */

/* 单个配置项的缓冲上限（取当前两份配置中较大者） */
#define MB_CFG_BUF_SIZE \
    ((sizeof(master_cfg_t) > sizeof(modbus_cfg_t)) ? \
     (uint16_t)sizeof(master_cfg_t) : (uint16_t)sizeof(modbus_cfg_t))

/* 每项前 4 字节是 magic，禁止通过 Modbus 写入 */
#define MB_CFG_RESERVED         ((uint16_t)sizeof(uint32_t))

/* RTU 帧间隔：9600bps 下 3.5 字符约 4ms，取 5ms */
#define MB_FRAME_GAP_MS         5U
#define MB_RX_MAX               256U
#define MB_TASK_STACK           1024U
#define MB_TASK_PRIO            3U

/* ---------------- 内部状态 ---------------- */

static uint8_t s_slave_addr = 1U;
static hal_uart_t *s_uart;
static ros_task_t s_task;
static uint8_t s_stack[MB_TASK_STACK];
static uint8_t s_rx[MB_RX_MAX];
static uint8_t s_tx[MODBUS_RTU_MAX_ADU];
static uint8_t s_cfg_buf[MB_CFG_BUF_SIZE];
static const config_item_t *s_cfg_item;     /* s_cfg_buf 当前对应的配置项 */

/* ---------------- 配置项命中 ---------------- */

/* 配置项占用的寄存器数（字节数向上取整） */
static uint16_t mb_item_regs(const config_item_t *item)
{
    return (uint16_t)((item->size + 1U) / 2U);
}

/* 按寄存器地址查找命中的配置项，offset 返回项内寄存器下标 */
static const config_item_t *mb_item_find(uint16_t reg, uint16_t *offset)
{
    uint32_t i;
    uint32_t n = config_item_count();

    for (i = 0U; i < n; i++) {
        const config_item_t *item = config_item_at(i);
        uint16_t off;

        if (item == NULL || item->size > MB_CFG_BUF_SIZE ||
            reg < item->register_address) {
            continue;
        }
        off = (uint16_t)(reg - item->register_address);
        if (off < mb_item_regs(item)) {
            *offset = off;
            return item;
        }
    }
    return NULL;
}

/* 取配置项内容：首次访问从 KV 加载，之后复用同一缓冲 */
static uint8_t *mb_item_data(const config_item_t *item)
{
    if (s_cfg_item != item) {
        void *loaded = config_load(item->id);

        if (loaded == NULL) {
            s_cfg_item = NULL;
            return NULL;
        }
        memcpy(s_cfg_buf, loaded, item->size);
        ros_mem_free(loaded);
        s_cfg_item = item;
    }
    return s_cfg_buf;
}

/* FC03：读保持寄存器；未命中配置项的地址返回 0 */
static int mb_read_regs(uint16_t addr, uint16_t qty, uint16_t *regs, void *user)
{
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > 0x10000U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        const config_item_t *item;
        const uint8_t *data;
        uint16_t off;
        uint16_t pos;

        item = mb_item_find((uint16_t)(addr + i), &off);
        data = (item != NULL) ? mb_item_data(item) : NULL;
        if (data == NULL) {
            regs[i] = 0U;
            continue;
        }
        /* 寄存器值 = 结构体对应的 16 位单元（ARM 小端，低字节在前） */
        pos = (uint16_t)(off * 2U);
        regs[i] = (uint16_t)data[pos];
        if ((uint16_t)(pos + 1U) < item->size) {
            regs[i] = (uint16_t)(regs[i] | ((uint16_t)data[pos + 1U] << 8));
        }
    }
    return 0;
}

/* FC06 / FC10：写寄存器；命中项后整体写回 KV，失败由协议层回异常 03 */
static int mb_write_regs(uint16_t addr, const uint16_t *regs, uint16_t qty,
                         void *user)
{
    const config_item_t *item;
    uint16_t off;
    uint8_t *data;
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > 0x10000U) {
        return -1;
    }

    item = mb_item_find(addr, &off);
    if (item == NULL || (uint32_t)off + qty > mb_item_regs(item)) {
        return -1;                          /* 未命中或跨越配置项 */
    }
    if ((uint32_t)off * 2U < MB_CFG_RESERVED) {
        return -1;                          /* magic 区只读 */
    }
    data = mb_item_data(item);
    if (data == NULL) {
        return -1;
    }

    for (i = 0U; i < qty; i++) {
        uint16_t pos = (uint16_t)((off + i) * 2U);

        data[pos] = (uint8_t)(regs[i] & 0xFFU);
        if ((uint16_t)(pos + 1U) < item->size) {
            data[pos + 1U] = (uint8_t)(regs[i] >> 8);
        }
    }
    if (config_save(item->id, data, item->size) != CONFIG_OK) {
        return -1;
    }

    /* 刷新应用内存副本：从站地址立即生效，波特率等重启后生效 */
    (void)app_config_reload();
    if (strcmp(item->id, APP_CFG_KEY_MODBUS) == 0) {
        const modbus_cfg_t *mb = app_config_modbus();

        s_slave_addr = (mb->address >= 1U && mb->address <= 247U) ?
                       mb->address : 1U;
    }
    return 0;
}

static const modbus_server_if_t s_slave_if = {
    .read_holding = mb_read_regs,
    .write_regs = mb_write_regs,
    .user = NULL
};

/* ---------------- 接收任务 ---------------- */

static void modbus_handle_frame(uint32_t len)
{
    uint32_t out_len = 0U;
    int rc;

    rc = modbus_server_process(s_slave_addr, &s_slave_if,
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

        while (hal_uart_receive(uart, &ch, 1U, 0U) > 0) {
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

    (void)ros_task_create(&s_task, "modbus", MB_TASK_PRIO, modbus_task,
                          s_uart, s_stack, sizeof(s_stack));
    LOG_I("modbus", "slave addr=%u uart1 9600 8N1", (unsigned)s_slave_addr);
}
