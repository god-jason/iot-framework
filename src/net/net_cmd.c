/*
 * net_cmd.c - net 组件的命令注册（ping）
 *
 * 由应用在 app_cmd.c 调用 net_cmd_register() 注册到全局命令表。
 */

#include "net_cmd.h"

#include "net.h"
#include "ros.h"
#include "common.h"
#include "roshell.h"

typedef struct {
    const char *addr;       /* 已解析的 IP，用于逐包输出 */
} net_ping_ctx_t;

static void net_ping_reply(uint32_t seq, uint32_t rtt, bool ok, void *user)
{
    const net_ping_ctx_t *ctx = (const net_ping_ctx_t *)user;

    if (ok) {
        LOG_I("net", "64 bytes from %s: seq=%u time=%u ms",
              (ctx != NULL) ? ctx->addr : "?", (unsigned)seq,
              (unsigned)rtt);
    } else {
        ros_printf("request timeout: seq=%u\n", (unsigned)seq);
    }
}

static int net_ping_cmd(roshell_t *rs, int argc, char **argv,
                    const rs_args_parsed_t *parsed, void *user)
{
    (void)rs;
    (void)argc;
    (void)argv;
    (void)user;
    const char *host = NULL;
    uint32_t count = 4U;
    uint32_t timeout = 1000U;
    uint32_t interval = 1000U;
    net_ping_ctx_t pctx;
    net_ping_stat_t stat;
    char ip[32];
    int rc;

    if (!rs_args_get_str(parsed, 0U, &host) || host == NULL) {
        ros_puts("usage: ping <host> [--count|-c n] [--timeout|-t ms] "
                 "[--interval|-i ms]");
        return -1;
    }
    (void)rs_args_get_uint(parsed, 1U, &count);
    (void)rs_args_get_uint(parsed, 2U, &timeout);
    (void)rs_args_get_uint(parsed, 3U, &interval);
    if (count == 0U) {
        count = 4U;
    }

    rc = net_dns_resolve(host, ip, sizeof(ip));
    if (rc != NET_OK) {
        ros_puts("ping: cannot resolve host");
        return -1;
    }
    LOG_I("net", "PING %s (%s)", host, ip);

    pctx.addr = ip;
    memset(&stat, 0, sizeof(stat));
    rc = net_ping(ip, count, interval, timeout, net_ping_reply, &pctx, &stat);
    if (rc == NET_ERR_NOT_SUPPORTED) {
        ros_puts("ping: not supported by network backend");
        return -1;
    }
    if (rc != NET_OK) {
        ros_puts("ping: network unavailable");
        return -1;
    }

    LOG_I("net", "--- %s ping statistics ---", host);
    LOG_I("net", "%u packets transmitted, %u received, %u%% packet loss",
          (unsigned)stat.sent, (unsigned)stat.received,
          (unsigned)((stat.sent != 0U)
                     ? ((stat.sent - stat.received) * 100U / stat.sent)
                     : 0U));
    if (stat.received != 0U) {
        LOG_I("net", "rtt min/avg/max = %u/%u/%u ms",
              (unsigned)stat.min_ms, (unsigned)stat.avg_ms,
              (unsigned)stat.max_ms);
    }
    return 0;
}

static const rs_args_t s_ping_args[] = {
    { "host", 0, RS_ARGS_TYPE_STR, true, true, NULL, "host name or IPv4" },
    { "count", 'c', RS_ARGS_TYPE_UINT, false, false, "4", "echo count" },
    { "timeout", 't', RS_ARGS_TYPE_UINT, false, false, "1000", "timeout ms" },
    { "interval", 'i', RS_ARGS_TYPE_UINT, false, false, "1000", "interval ms" }
};

static const rs_cmd_t s_ping_def = {
    "ping", "ICMP echo via net_ping", NULL, NULL, s_ping_args, 4U, net_ping_cmd, NULL
};

int net_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;                       /* 幂等：重复调用只注册一次 */
    }
    ready = true;
    return (rs_cmd_register(&s_ping_def) == 0) ? 0 : -1;
}
