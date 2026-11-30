/*
 * app_modbus_server.c - 基于 src/net 的 Modbus TCP 服务端
 *
 * 所有 socket 操作都走 src/net 的封装（net_listen / net_accept /
 * net_select / net_recv / net_send / net_close），不直接调用系统 socket。
 *
 * 组帧规则：MBAP 头 7 字节，长度域（大端）= unit + PDU，
 * 因此完整 ADU 长度 = 6 + 长度域。接收缓冲允许半包与多个帧粘连。
 *
 * 支持多实例：每个实例一套监听 socket + 连接表 + 服务任务，
 * 因此可以同时跑"配置服务(502)"和"网关模拟设备(15020)"。
 */

#include "app_modbus_server.h"

#include "log.h"
#include "modbus.h"
#include "net.h"
#include "ros.h"
#include "ros_mem.h"

#include <stddef.h>
#include <string.h>

/* 连接槽位上限（与 net_select 的可等待数量匹配） */
#define MB_SRV_CONN_LIMIT   16U
/* 接收缓冲：至少容纳一个最大 ADU，并允许粘包 */
#define MB_SRV_RX_MAX       (MODBUS_TCP_MAX_ADU * 2U)
#define MB_SRV_TIMEOUT_MS   100U
#define MB_SRV_STACK        4096U
#define MB_SRV_PRIO         4U

typedef struct {
    net_sock_t sock;
    uint8_t used;
    uint32_t rx_len;
    void *conn_data;
    uint8_t rx[MB_SRV_RX_MAX];
    uint8_t tx[MODBUS_TCP_MAX_ADU];
} mb_srv_conn_t;

struct app_modbus_server {
    net_sock_t listen;
    mb_srv_conn_t *conns;
    uint32_t max_clients;
    uint32_t conn_data_size;
    app_modbus_server_fn handler;
    void *user;
    bool running;
    ros_task_t task;
    uint8_t task_stack[MB_SRV_STACK];
};

static uint16_t srv_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

/* 关闭一个连接并释放其私有数据 */
static void srv_conn_close(app_modbus_server_t *s, mb_srv_conn_t *c,
                           const char *why)
{
    if (c->used == 0U) {
        return;
    }
    LOG_I("modbus", "tcp master disconnected: %s", why);
    (void)net_close(&c->sock);
    if (c->conn_data != NULL) {
        ros_mem_free(c->conn_data);
        c->conn_data = NULL;
    }
    c->used = 0U;
    c->rx_len = 0U;
}

/* 从接收缓冲中提取完整 MBAP 帧，回调应用层并回发响应 */
static void srv_conn_process(app_modbus_server_t *s, mb_srv_conn_t *c)
{
    uint32_t off = 0U;

    while ((c->rx_len - off) >= MODBUS_TCP_MBAP_LEN) {
        uint16_t len_field = srv_be16(&c->rx[off + 4U]);
        uint32_t total;
        uint32_t resp_len;

        if (len_field < 2U ||
            len_field > (MODBUS_TCP_MAX_ADU - MODBUS_TCP_MBAP_LEN + 1U)) {
            srv_conn_close(s, c, "invalid mbap length");
            return;
        }
        total = 6U + (uint32_t)len_field;
        if ((c->rx_len - off) < total) {
            break;                          /* 半包，等待后续数据 */
        }

        resp_len = s->handler(&c->rx[off], total, c->tx, sizeof(c->tx),
                              c->conn_data, s->user);
        if (resp_len >= MODBUS_TCP_MBAP_LEN && resp_len <= sizeof(c->tx)) {
            /* 回显事务标识 */
            c->tx[0] = c->rx[off];
            c->tx[1] = c->rx[off + 1U];
            if (net_send(&c->sock, c->tx, resp_len) != (int)resp_len) {
                srv_conn_close(s, c, "send failed");
                return;
            }
        }
        off += total;
    }

    if (off > 0U) {
        c->rx_len -= off;
        memmove(&c->rx[0], &c->rx[off], c->rx_len);
    }
}

/* 连接可读：读入缓冲并处理 */
static void srv_conn_read(app_modbus_server_t *s, mb_srv_conn_t *c)
{
    uint32_t space;
    int n;

    if (c->rx_len >= sizeof(c->rx)) {
        srv_conn_close(s, c, "rx overflow");
        return;
    }
    space = (uint32_t)sizeof(c->rx) - c->rx_len;
    n = net_recv(&c->sock, &c->rx[c->rx_len], space, 0U);
    if (n == NET_ERR_CLOSED) {
        srv_conn_close(s, c, "peer closed");
    } else if (n > 0) {
        c->rx_len += (uint32_t)n;
        srv_conn_process(s, c);
    } else if (n < 0) {
        srv_conn_close(s, c, "recv error");
    }
}

/* 接受新主站：分配空闲槽位与私有数据，槽位满则拒绝 */
static void srv_accept(app_modbus_server_t *s)
{
    net_sock_t client;
    uint32_t i;

    if (net_accept(&s->listen, &client) != NET_OK) {
        return;
    }
    for (i = 0U; i < s->max_clients; i++) {
        mb_srv_conn_t *c = &s->conns[i];

        if (c->used != 0U) {
            continue;
        }
        c->sock = client;
        c->used = 1U;
        c->rx_len = 0U;
        c->conn_data = NULL;
        if (s->conn_data_size > 0U) {
            c->conn_data = ros_mem_calloc(1U, s->conn_data_size);
            if (c->conn_data == NULL) {
                (void)net_close(&client);
                c->used = 0U;
                LOG_E("modbus", "tcp master: no memory");
                return;
            }
        }
        LOG_I("modbus", "tcp master #%u connected", (unsigned)(i + 1U));
        return;
    }
    (void)net_close(&client);
    LOG_W("modbus", "tcp master rejected: %u slots busy",
          (unsigned)s->max_clients);
}

/* 服务任务：多路等待监听句柄与所有已连接主站 */
static void srv_task(void *arg)
{
    app_modbus_server_t *s = (app_modbus_server_t *)arg;

    while (s->running) {
        net_sock_t *socks[1U + MB_SRV_CONN_LIMIT];
        bool readable[1U + MB_SRV_CONN_LIMIT];
        int map[1U + MB_SRV_CONN_LIMIT];
        uint32_t n = 0U;
        uint32_t i;
        int rc;

        socks[n] = &s->listen;
        map[n] = -1;
        n++;
        for (i = 0U; i < s->max_clients; i++) {
            if (s->conns[i].used != 0U) {
                socks[n] = &s->conns[i].sock;
                map[n] = (int)i;
                n++;
            }
        }

        rc = net_select(socks, n, MB_SRV_TIMEOUT_MS, readable);
        if (rc <= 0) {
            /* 超时/错误：必须让出 CPU，否则单线程协作调度下会饿死 shell 等任务 */
            ros_sleep_ms(1U);
            continue;
        }
        if (readable[0]) {
            srv_accept(s);
        }
        for (i = 1U; i < n; i++) {
            if (readable[i] && map[i] >= 0) {
                mb_srv_conn_t *c = &s->conns[map[i]];

                if (c->used != 0U) {
                    srv_conn_read(s, c);
                }
            }
        }
    }
}

/* ============================== 实例管理 ============================== */

app_modbus_server_t *app_modbus_server_open(uint16_t port, uint32_t max_clients,
                                            uint32_t conn_data_size,
                                            app_modbus_server_fn handler,
                                            void *user)
{
    app_modbus_server_t *s;
    uint32_t i;

    if (handler == NULL || port == 0U || max_clients == 0U ||
        max_clients > MB_SRV_CONN_LIMIT) {
        return NULL;
    }

    s = (app_modbus_server_t *)ros_mem_calloc(1U, sizeof(*s));
    if (s == NULL) {
        return NULL;
    }
    s->handler = handler;
    s->user = user;
    s->max_clients = max_clients;
    s->conn_data_size = conn_data_size;
    s->listen.fd = (intptr_t)(-1);

    s->conns = (mb_srv_conn_t *)ros_mem_calloc(max_clients, sizeof(mb_srv_conn_t));
    if (s->conns == NULL) {
        ros_mem_free(s);
        return NULL;
    }
    for (i = 0U; i < max_clients; i++) {
        s->conns[i].sock.fd = (intptr_t)(-1);
    }

    if (net_listen(&s->listen, port, 4U) != NET_OK) {
        ros_mem_free(s->conns);
        ros_mem_free(s);
        return NULL;
    }

    s->running = true;
    if (ros_task_create(&s->task, "modbus-srv", MB_SRV_PRIO, srv_task, s,
                        s->task_stack, sizeof(s->task_stack)) != ROS_OK) {
        s->running = false;
        (void)net_close(&s->listen);
        ros_mem_free(s->conns);
        ros_mem_free(s);
        return NULL;
    }
    return s;
}

void app_modbus_server_close(app_modbus_server_t *s)
{
    uint32_t i;

    if (s == NULL) {
        return;
    }
    s->running = false;
    for (i = 0U; i < s->max_clients; i++) {
        if (s->conns[i].used != 0U) {
            (void)net_close(&s->conns[i].sock);
            if (s->conns[i].conn_data != NULL) {
                ros_mem_free(s->conns[i].conn_data);
                s->conns[i].conn_data = NULL;
            }
            s->conns[i].used = 0U;
        }
    }
    (void)net_close(&s->listen);
    ros_mem_free(s->conns);
    ros_mem_free(s);
}

/* ============================== 兼容单实例接口 ============================== */

static app_modbus_server_t *s_legacy;

int app_modbus_server_start(uint16_t port, uint32_t max_clients,
                            uint32_t conn_data_size,
                            app_modbus_server_fn handler, void *user)
{
    if (s_legacy != NULL) {
        return -1;                         /* 单实例接口只能有一个 */
    }
    s_legacy = app_modbus_server_open(port, max_clients, conn_data_size,
                                      handler, user);
    return (s_legacy != NULL) ? 0 : -1;
}

void app_modbus_server_stop(void)
{
    app_modbus_server_close(s_legacy);
    s_legacy = NULL;
}
