/*
 * app_modbus_server.c - 基于 src/net 的 Modbus TCP 服务端
 *
 * 所有 socket 操作都走 src/net 的封装（net_listen / net_accept /
 * net_select / net_recv / net_send / net_close），不直接调用系统 socket。
 *
 * 组帧规则：MBAP 头 7 字节，长度域（大端）= unit + PDU，
 * 因此完整 ADU 长度 = 6 + 长度域。接收缓冲允许半包与多个帧粘连。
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

static struct {
    net_sock_t listen;
    mb_srv_conn_t *conns;
    uint32_t max_clients;
    uint32_t conn_data_size;
    app_modbus_server_fn handler;
    void *user;
    bool running;
} s_srv;

static ros_task_t s_task;
static uint8_t s_task_stack[MB_SRV_STACK];

static uint16_t srv_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

/* 关闭一个连接并释放其私有数据 */
static void srv_conn_close(mb_srv_conn_t *c, const char *why)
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
static void srv_conn_process(mb_srv_conn_t *c)
{
    uint32_t off = 0U;

    while ((c->rx_len - off) >= MODBUS_TCP_MBAP_LEN) {
        uint16_t len_field = srv_be16(&c->rx[off + 4U]);
        uint32_t total;
        uint32_t resp_len;

        if (len_field < 2U ||
            len_field > (MODBUS_TCP_MAX_ADU - MODBUS_TCP_MBAP_LEN + 1U)) {
            srv_conn_close(c, "invalid mbap length");
            return;
        }
        total = 6U + (uint32_t)len_field;
        if ((c->rx_len - off) < total) {
            break;                          /* 半包，等待后续数据 */
        }

        resp_len = s_srv.handler(&c->rx[off], total, c->tx, sizeof(c->tx),
                                 c->conn_data, s_srv.user);
        if (resp_len >= MODBUS_TCP_MBAP_LEN && resp_len <= sizeof(c->tx)) {
            /* 回显事务标识 */
            c->tx[0] = c->rx[off];
            c->tx[1] = c->rx[off + 1U];
            if (net_send(&c->sock, c->tx, resp_len) != (int)resp_len) {
                srv_conn_close(c, "send failed");
                return;
            }
        }
        off += total;
    }

    if (off > 0U) {
        c->rx_len -= off;
        memmove(c->rx, &c->rx[off], c->rx_len);
    }
}

/* 连接可读：读入缓冲并处理 */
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

/* 接受新主站：分配空闲槽位与私有数据，槽位满则拒绝 */
static void srv_accept(void)
{
    net_sock_t client;
    uint32_t i;

    if (net_accept(&s_srv.listen, &client) != NET_OK) {
        return;
    }
    for (i = 0U; i < s_srv.max_clients; i++) {
        mb_srv_conn_t *c = &s_srv.conns[i];

        if (c->used != 0U) {
            continue;
        }
        c->sock = client;
        c->used = 1U;
        c->rx_len = 0U;
        c->conn_data = NULL;
        if (s_srv.conn_data_size > 0U) {
            c->conn_data = ros_mem_calloc(1U, s_srv.conn_data_size);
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
          (unsigned)s_srv.max_clients);
}

/* 服务任务：多路等待监听句柄与所有已连接主站 */
static void srv_task(void *arg)
{
    (void)arg;

    while (s_srv.running) {
        net_sock_t *socks[1U + MB_SRV_CONN_LIMIT];
        bool readable[1U + MB_SRV_CONN_LIMIT];
        int map[1U + MB_SRV_CONN_LIMIT];
        uint32_t n = 0U;
        uint32_t i;
        int rc;

        socks[n] = &s_srv.listen;
        map[n] = -1;
        n++;
        for (i = 0U; i < s_srv.max_clients; i++) {
            if (s_srv.conns[i].used != 0U) {
                socks[n] = &s_srv.conns[i].sock;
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
}

int app_modbus_server_start(uint16_t port, uint32_t max_clients,
                            uint32_t conn_data_size,
                            app_modbus_server_fn handler, void *user)
{
    uint32_t i;

    if (s_srv.running || handler == NULL || port == 0U ||
        max_clients == 0U || max_clients > MB_SRV_CONN_LIMIT) {
        return -1;
    }

    memset(&s_srv, 0, sizeof(s_srv));
    s_srv.handler = handler;
    s_srv.user = user;
    s_srv.max_clients = max_clients;
    s_srv.conn_data_size = conn_data_size;
    s_srv.listen.fd = (intptr_t)(-1);

    s_srv.conns = ros_mem_calloc(max_clients, sizeof(mb_srv_conn_t));
    if (s_srv.conns == NULL) {
        return -1;
    }
    for (i = 0U; i < max_clients; i++) {
        s_srv.conns[i].sock.fd = (intptr_t)(-1);
    }

    if (net_listen(&s_srv.listen, port, 4U) != NET_OK) {
        ros_mem_free(s_srv.conns);
        s_srv.conns = NULL;
        return -1;
    }

    s_srv.running = true;
    if (ros_task_create(&s_task, "modbus-srv", MB_SRV_PRIO, srv_task, NULL,
                        s_task_stack, sizeof(s_task_stack)) != ROS_OK) {
        s_srv.running = false;
        (void)net_close(&s_srv.listen);
        ros_mem_free(s_srv.conns);
        s_srv.conns = NULL;
        return -1;
    }
    return 0;
}
