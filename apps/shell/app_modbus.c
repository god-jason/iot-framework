/*
 * app_modbus.c - PC Shell 的 Modbus TCP 从站
 *
 * 传输层：src/net 监听 TCP 端口，按 MBAP 头组帧，多主站并发接入；
 * 数据处理：复用 src/modbus_server 的 RTU PDU 处理（app 层做 MBAP<->RTU 转换）；
 * 寄存器映射：按 src/config 注册项的 register_address + size 命中配置结构体。
 *
 * 说明：库已改为 RTU-only，MBAP 组帧与事务标识回显由本文件负责。
 */

#include "app_modbus.h"

#include "config.h"
#include "log.h"
#include "master_config.h"
#include "modbus-server-config.h"
#include "modbus.h"
#include "net.h"
#include "ros.h"
#include "ros_mem.h"

#include <stddef.h>
#include <string.h>

/* ---------------- 参数 ---------------- */

#define MB_TCP_PORT             502U
#define MB_TCP_MBAP_LEN         7U
#define MB_TCP_MAX_ADU          (MODBUS_RTU_MAX_ADU + 4U)

#define MB_SRV_CONN_LIMIT       4U
#define MB_SRV_RX_MAX           (MB_TCP_MAX_ADU * 2U)
#define MB_SRV_TIMEOUT_MS       100U
#define MB_SRV_STACK            4096U
#define MB_SRV_PRIO             4U

/* 单个配置项的缓冲上限（取当前配置中较大者） */
#define MB_CFG_BUF_SIZE \
    ((sizeof(master_cfg_t) > sizeof(modbus_server_cfg_t)) ? \
     (uint16_t)sizeof(master_cfg_t) : (uint16_t)sizeof(modbus_server_cfg_t))

/* ---------------- 连接与配置缓存 ---------------- */

typedef struct {
    uint8_t cfg_buf[MB_CFG_BUF_SIZE];
    const config_item_t *cfg_item;
} mb_conn_t;

typedef struct {
    net_sock_t sock;
    uint8_t used;
    uint32_t rx_len;
    mb_conn_t data;
    uint8_t rx[MB_SRV_RX_MAX];
    uint8_t tx[MB_TCP_MAX_ADU];
} mb_srv_conn_t;

static struct {
    net_sock_t listen;
    mb_srv_conn_t conns[MB_SRV_CONN_LIMIT];
    ros_task_t *task;
    volatile bool stop;
    bool running;
} s_srv;

/* ---------------- 配置项命中 ---------------- */

static uint16_t mb_item_regs(const config_item_t *item)
{
    return (uint16_t)((item->size + 1U) / 2U);
}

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

/* 取配置项内容：首次访问加载，之后复用该连接的缓冲 */
static uint8_t *mb_item_data(mb_conn_t *c, const config_item_t *item)
{
    void *loaded;

    if (c->cfg_item != item) {
        loaded = config_load(item->id);
        if (loaded == NULL) {
            c->cfg_item = NULL;
            return NULL;
        }
        memcpy(c->cfg_buf, loaded, item->size);
        ros_mem_free(loaded);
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

/* FC06 / FC10：写寄存器；命中项后整体写回配置后端 */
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
    return (config_save(item->id, data, item->size) == CONFIG_OK) ? 0 : -1;
}

static const modbus_server_if_t s_slave_if = {
    .read_holding = mb_read_regs,
    .write_regs = mb_write_regs,
    .user = NULL                             /* 每帧替换为连接上下文 */
};

/* ---------------- MBAP <-> RTU ---------------- */

static uint16_t mb_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static void mb_put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)(v & 0xFFU);
}

/*
 * 处理一条完整 MBAP 帧，生成 MBAP 响应。
 * 返回响应长度；0 表示不回复（如广播）。
 */
static uint32_t mb_handle_frame(mb_srv_conn_t *c, const uint8_t *in,
                                uint32_t in_len, uint8_t *out,
                                uint32_t out_cap)
{
    uint8_t rtu_in[MODBUS_RTU_MAX_ADU];
    uint8_t rtu_out[MODBUS_RTU_MAX_ADU];
    uint16_t len_field;
    uint32_t pdu_len;
    uint32_t rtu_len;
    uint32_t out_len = 0U;
    uint16_t crc;
    modbus_server_if_t iface = s_slave_if;
    int rc;

    if (in_len < MB_TCP_MBAP_LEN + 2U) {
        return 0U;
    }
    len_field = mb_be16(&in[4]);
    if (len_field < 2U ||
        (uint32_t)MB_TCP_MBAP_LEN + (uint32_t)len_field > in_len) {
        return 0U;
    }
    pdu_len = (uint32_t)len_field - 1U;

    /* MBAP -> RTU：unit + PDU + CRC */
    rtu_in[0] = in[6];
    memcpy(&rtu_in[1], &in[MB_TCP_MBAP_LEN], pdu_len);
    crc = modbus_crc16(rtu_in, 1U + pdu_len);
    rtu_in[1U + pdu_len] = (uint8_t)(crc & 0xFFU);
    rtu_in[2U + pdu_len] = (uint8_t)(crc >> 8);
    rtu_len = 3U + pdu_len;

    c->data.cfg_item = NULL;                /* 每帧重新加载，读取最新配置 */
    iface.user = &c->data;

    rc = modbus_server_process(in[6], &iface, rtu_in, rtu_len,
                               rtu_out, sizeof(rtu_out), &out_len);
    if (rc != 0 || out_len < 4U) {
        return 0U;                          /* 非法帧/广播：不回复 */
    }

    /* RTU -> MBAP：TID 原样回显，PID=0，LEN=unit(C 保留) + PDU */
    if (out_cap < MB_TCP_MBAP_LEN + out_len - 2U) {
        return 0U;
    }
    out[0] = in[0];                         /* TID 高 */
    out[1] = in[1];                         /* TID 低 */
    out[2] = 0U;                            /* PID */
    out[3] = 0U;
    mb_put_be16(&out[4], (uint16_t)(out_len - 2U));
    out[6] = rtu_out[0];
    memcpy(&out[MB_TCP_MBAP_LEN], &rtu_out[1], out_len - 3U);
    return MB_TCP_MBAP_LEN + out_len - 3U;
}

/* ---------------- TCP 服务端 ---------------- */

static void srv_conn_close(mb_srv_conn_t *c, const char *why)
{
    if (c->used == 0U) {
        return;
    }
    LOG_I("modbus", "tcp master disconnected: %s", why);
    (void)net_close(&c->sock);
    c->sock.fd = -1;
    c->used = 0U;
    c->rx_len = 0U;
    c->data.cfg_item = NULL;
}

static void srv_conn_process(mb_srv_conn_t *c)
{
    uint32_t off = 0U;

    while ((c->rx_len - off) >= MB_TCP_MBAP_LEN) {
        uint16_t len_field = mb_be16(&c->rx[off + 4U]);
        uint32_t total;

        if (len_field < 2U || len_field > (MB_TCP_MAX_ADU - MB_TCP_MBAP_LEN)) {
            srv_conn_close(c, "invalid mbap length");
            return;
        }
        total = 6U + (uint32_t)len_field;
        if ((c->rx_len - off) < total) {
            break;                          /* 半包 */
        }

        uint32_t resp = mb_handle_frame(c, &c->rx[off], total,
                                        c->tx, sizeof(c->tx));

        if (resp > 0U &&
            net_send(&c->sock, c->tx, resp) != (int)resp) {
            srv_conn_close(c, "send failed");
            return;
        }
        off += total;
    }

    if (off > 0U) {
        c->rx_len -= off;
        memmove(&c->rx[0], &c->rx[off], c->rx_len);
    }
}

static void srv_conn_read(mb_srv_conn_t *c)
{
    uint32_t space;
    int n;

    if (c->rx_len >= sizeof(c->rx)) {
        srv_conn_close(c, "rx overflow");
        return;
    }
    space = (uint32_t)sizeof(c->rx) - c->rx_len;
    n = net_recv(&c->sock, &c->rx[c->rx_len], space, 0U);
    if (n == NET_ERR_CLOSED) {
        srv_conn_close(c, "peer closed");
    } else if (n > 0) {
        c->rx_len += (uint32_t)n;
        srv_conn_process(c);
    } else if (n < 0) {
        srv_conn_close(c, "recv error");
    }
}

static void srv_accept(void)
{
    net_sock_t client;
    uint32_t i;

    if (net_accept(&s_srv.listen, &client) != NET_OK) {
        return;
    }
    for (i = 0U; i < MB_SRV_CONN_LIMIT; i++) {
        mb_srv_conn_t *c = &s_srv.conns[i];

        if (c->used != 0U) {
            continue;
        }
        memset(c, 0, sizeof(*c));
        c->sock = client;
        c->used = 1U;
        LOG_I("modbus", "tcp master #%u connected", (unsigned)(i + 1U));
        return;
    }
    (void)net_close(&client);
    LOG_W("modbus", "tcp master rejected: %u slots busy",
          (unsigned)MB_SRV_CONN_LIMIT);
}

static void srv_task(void *arg)
{
    (void)arg;

    while (!s_srv.stop) {
        net_sock_t *socks[1U + MB_SRV_CONN_LIMIT];
        bool readable[1U + MB_SRV_CONN_LIMIT];
        int map[1U + MB_SRV_CONN_LIMIT];
        uint32_t n = 0U;
        uint32_t i;
        int rc;

        socks[n] = &s_srv.listen;
        map[n] = -1;
        n++;
        for (i = 0U; i < MB_SRV_CONN_LIMIT; i++) {
            if (s_srv.conns[i].used != 0U) {
                socks[n] = &s_srv.conns[i].sock;
                map[n] = (int)i;
                n++;
            }
        }

        rc = net_select(socks, n, MB_SRV_TIMEOUT_MS, readable);
        if (rc <= 0) {
            ros_sleep_ms(1U);              /* 超时/错误：让出 CPU */
            continue;
        }
        if (readable[0]) {
            srv_accept();
        }
        for (i = 1U; i < n; i++) {
            if (readable[i] && map[i] >= 0) {
                mb_srv_conn_t *c = &s_srv.conns[map[i]];

                if (c->used != 0U) {
                    srv_conn_read(c);
                }
            }
        }
    }
    ros_task_exit();
}

/* ---------------- 对外接口 ---------------- */

int app_modbus_server_start(uint16_t port)
{
    uint32_t i;

    if (s_srv.task != NULL) {
        return 0;
    }
    if (port == 0U) {
        port = MB_TCP_PORT;
    }
    if (net_init() != NET_OK) {
        return -1;
    }

    memset(&s_srv, 0, sizeof(s_srv));
    s_srv.listen.fd = -1;
    for (i = 0U; i < MB_SRV_CONN_LIMIT; i++) {
        s_srv.conns[i].sock.fd = -1;
    }
    if (net_listen(&s_srv.listen, port, 4U) != NET_OK) {
        LOG_E("modbus", "listen %u failed", (unsigned)port);
        net_deinit();
        return -1;
    }

    s_srv.stop = false;
    s_srv.task = ros_task_create_dynamic("modbus-tcp", MB_SRV_PRIO,
                                         srv_task, NULL, MB_SRV_STACK);
    if (s_srv.task == NULL) {
        (void)net_close(&s_srv.listen);
        net_deinit();
        return -1;
    }
    s_srv.running = true;
    LOG_I("modbus", "tcp slave listening on 0.0.0.0:%u", (unsigned)port);
    return 0;
}

void app_modbus_server_stop(void)
{
    uint32_t i;

    if (s_srv.task != NULL) {
        s_srv.stop = true;
        for (i = 0U; i < 100U; i++) {
            if (s_srv.task->state == ROS_TASK_TERMINATED) {
                break;
            }
            ros_sleep_ms(5U);
        }
        if (ros_task_destroy(s_srv.task) != ROS_OK) {
            LOG_E("modbus", "tcp task stop failed");
            return;
        }
        s_srv.task = NULL;
    }

    for (i = 0U; i < MB_SRV_CONN_LIMIT; i++) {
        if (s_srv.conns[i].used != 0U) {
            srv_conn_close(&s_srv.conns[i], "service stop");
        }
    }
    if (s_srv.listen.fd != -1) {
        (void)net_close(&s_srv.listen);
        s_srv.listen.fd = -1;
    }
    s_srv.running = false;
    net_deinit();
}

bool app_modbus_server_running(void)
{
    return s_srv.running;
}

void app_modbus_init(void)
{
    if (app_modbus_server_start(MB_TCP_PORT) != 0) {
        LOG_E("modbus", "start tcp server failed (port %u)",
              (unsigned)MB_TCP_PORT);
    }
}
