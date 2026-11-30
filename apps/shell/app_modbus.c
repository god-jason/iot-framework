/*
 * app_modbus.c - PC Shell 的 Modbus TCP 从站（寄存器映射层）
 *
 * 传输层由 app_modbus_server.c 提供（基于 src/net 封装）：
 *   监听 / 多主站接入 / MBAP 组帧 / 发送响应。
 * 本文件只负责：
 *   - 按 src/config 注册项的 register_address + size 命中配置；
 *   - 读写配置结构体内存的原始 16 位单元；
 *   - 写寄存器后保存到 KV 并刷新内存副本。
 */

#include "app_modbus.h"

#include "app_config.h"
#include "app_modbus_server.h"
#include "config.h"
#include "log.h"
#include "modbus.h"

#include <stddef.h>
#include <string.h>

/* ---------------- 参数 ---------------- */

#define MB_TCP_PORT             502U
#define MB_TCP_MAX_CLIENTS      4U

/* 单个配置项的缓冲上限（取当前两份配置中较大者） */
#define MB_CFG_BUF_SIZE \
    ((sizeof(master_cfg_t) > sizeof(modbus_cfg_t)) ? \
     (uint16_t)sizeof(master_cfg_t) : (uint16_t)sizeof(modbus_cfg_t))

/* 每项前 4 字节是 magic，禁止通过 Modbus 写入 */
#define MB_CFG_RESERVED         ((uint16_t)sizeof(uint32_t))

/* 每个连接独立的配置缓存（由服务端按连接分配） */
typedef struct {
    uint8_t cfg_buf[MB_CFG_BUF_SIZE];
    const config_item_t *cfg_item;
} mb_conn_t;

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

/* 取配置项内容：首次访问从 KV 加载，之后复用该连接的缓冲 */
static uint8_t *mb_item_data(mb_conn_t *c, const config_item_t *item)
{
    if (c->cfg_item != item) {
        if (config_load(item->id, c->cfg_buf, item->size) != CONFIG_OK) {
            c->cfg_item = NULL;
            return NULL;
        }
        c->cfg_item = item;
    }
    return c->cfg_buf;
}

/* ---------------- 寄存器读写 ---------------- */

/* FC03：读保持寄存器；未命中配置项的地址返回 0 */
static int mb_read_regs(uint16_t addr, uint16_t qty, uint16_t *regs, void *user)
{
    mb_conn_t *c = (mb_conn_t *)user;
    uint16_t i;

    if ((uint32_t)addr + qty > 0x10000U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        const config_item_t *item;
        const uint8_t *data;
        uint16_t off;
        uint16_t pos;

        item = mb_item_find((uint16_t)(addr + i), &off);
        data = (item != NULL) ? mb_item_data(c, item) : NULL;
        if (data == NULL) {
            regs[i] = 0U;
            continue;
        }
        /* 寄存器值 = 结构体对应的 16 位单元（小端，低字节在前） */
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
    mb_conn_t *c = (mb_conn_t *)user;
    const config_item_t *item;
    uint16_t off;
    uint8_t *data;
    uint16_t i;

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
    data = mb_item_data(c, item);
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

    /* 刷新应用内存副本（配置文件同样走 KV） */
    (void)app_config_reload();
    return 0;
}

static const modbus_slave_if_t s_slave_if = {
    .read_holding = mb_read_regs,
    .write_regs = mb_write_regs,
    .user = NULL                             /* 每帧替换为连接上下文 */
};

/* ---------------- 服务端回调 ---------------- */

/* 处理一条完整 ADU，返回响应长度（0 表示不回复） */
static uint32_t mb_handle_adu(const uint8_t *in, uint32_t in_len,
                              uint8_t *out, uint32_t out_cap,
                              void *conn_data, void *user)
{
    mb_conn_t *c = (mb_conn_t *)conn_data;
    modbus_slave_if_t iface = s_slave_if;
    uint32_t out_len = 0U;
    int rc;

    (void)user;
    if (c == NULL || in_len < MODBUS_TCP_MBAP_LEN + 2U) {
        return 0U;
    }

    c->cfg_item = NULL;                     /* 每帧重新加载，读到最新配置 */
    iface.user = c;
    /* 单元标识按请求原样接受（TCP 常用 1 / 0xFF / 0） */
    rc = modbus_slave_process(MODBUS_TCP, in[6], &iface, in, in_len,
                              out, out_cap, &out_len);
    return (rc == 0) ? out_len : 0U;
}

void app_modbus_init(void)
{
    (void)modbus_init();

    if (app_modbus_server_start(MB_TCP_PORT, MB_TCP_MAX_CLIENTS,
                                (uint32_t)sizeof(mb_conn_t),
                                mb_handle_adu, NULL) != 0) {
        LOG_E("modbus", "start tcp server failed (port %u)",
              (unsigned)MB_TCP_PORT);
        return;
    }
    LOG_I("modbus", "modbus tcp service listening on 0.0.0.0:%u",
          (unsigned)MB_TCP_PORT);
}
