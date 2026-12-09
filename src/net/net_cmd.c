/*
 * net_cmd.c - net 组件的命令注册（ping）
 *
 * 由应用在 app_cmd.c 调用 net_cmd_register() 注册到全局命令表。
 */

#include "net_cmd.h"

#include "net.h"
#include "ros.h"
#include "common.h"
#include "command.h"

#include <string.h>

typedef struct {
    const char *addr;       /* 已解析的 IP，用于逐包输出 */
} net_ping_ctx_t;

static void net_ping_reply(uint32_t seq, uint32_t rtt, bool ok, void *user)
{
    const net_ping_ctx_t *ctx = (const net_ping_ctx_t *)user;

    if (ok) {
        LOG_INFO("net", "64 bytes from %s: seq=%u time=%u ms",
              (ctx != NULL) ? ctx->addr : "?", (unsigned)seq,
              (unsigned)rtt);
    } else {
        ros_printf("request timeout: seq=%u\n", (unsigned)seq);
    }
}

static int net_ping_cmd(cmd_ctx_t *ctx, const char *args)
{
    char buf[128];
    char *argv[10];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 10);
    const char *host = NULL;
    uint32_t count = 4U;
    uint32_t timeout = 1000U;
    uint32_t interval = 1000U;
    net_ping_ctx_t pctx;
    net_ping_stat_t stat;
    char ip[32];
    int i;
    int rc;

    for (i = 0; i < argc; i++) {
        const char *a = argv[i];

        if (strcmp(a, "--count") == 0 || strcmp(a, "-c") == 0) {
            if (++i < argc) {
                (void)cmd_arg_uint(argv[i], &count);
            }
        } else if (strcmp(a, "--timeout") == 0 || strcmp(a, "-t") == 0) {
            if (++i < argc) {
                (void)cmd_arg_uint(argv[i], &timeout);
            }
        } else if (strcmp(a, "--interval") == 0 || strcmp(a, "-i") == 0) {
            if (++i < argc) {
                (void)cmd_arg_uint(argv[i], &interval);
            }
        } else if (host == NULL) {
            host = a;
        }
    }
    if (host == NULL) {
        cmd_printf(ctx, "usage: ping <host> [--count|-c n] [--timeout|-t ms] "
                        "[--interval|-i ms]\n");
        return -1;
    }
    if (count == 0U) {
        count = 4U;
    }

    rc = net_dns_resolve(host, ip, sizeof(ip));
    if (rc != NET_OK) {
        cmd_printf(ctx, "ping: cannot resolve host\n");
        return -1;
    }
    LOG_INFO("net", "PING %s (%s)", host, ip);

    pctx.addr = ip;
    memset(&stat, 0, sizeof(stat));
    rc = net_ping(ip, count, interval, timeout, net_ping_reply, &pctx, &stat);
    if (rc == NET_ERR_NOT_SUPPORTED) {
        cmd_printf(ctx, "ping: not supported by network backend\n");
        return -1;
    }
    if (rc != NET_OK) {
        cmd_printf(ctx, "ping: network unavailable\n");
        return -1;
    }

    LOG_INFO("net", "--- %s ping statistics ---", host);
    LOG_INFO("net", "%u packets transmitted, %u received, %u%% packet loss",
          (unsigned)stat.sent, (unsigned)stat.received,
          (unsigned)((stat.sent != 0U)
                     ? ((stat.sent - stat.received) * 100U / stat.sent)
                     : 0U));
    if (stat.received != 0U) {
        LOG_INFO("net", "rtt min/avg/max = %u/%u/%u ms",
              (unsigned)stat.min_ms, (unsigned)stat.avg_ms,
              (unsigned)stat.max_ms);
    }
    return 0;
}

static const cmd_t s_ping_def = {
    "ping", "ICMP echo via net_ping", net_ping_cmd, NULL, NULL, NULL, NULL
};

int net_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;                       /* 幂等：重复调用只注册一次 */
    }
    ready = true;
    return (cmd_register(&s_ping_def) == 0) ? 0 : -1;
}
