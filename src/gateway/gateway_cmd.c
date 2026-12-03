/*
 * gateway_cmd.c - 网关调试命令
 *
 *   gw status            主站/设备/值表概览
 *   gw load [dir]        重新加载主站、设备与物模型（读目录下的 JSON）
 *   gw poll [dev]        立即采集一次并打印结果
 *   gw dump [dev]        打印缓存中的值与质量
 *   gw report [all]      立即上报（all = 忽略变化阈值）
 *   gw start / gw stop   启停采集任务
 */

#include "gateway_cmd.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "command.h"
#include "master.h"

#include <string.h>
#include <stdio.h>

/* 定点格式化（不依赖 printf 的 %f：newlib-nano 下 %f 不可用） */
static void fmt_value(float value, char *out, uint32_t cap)
{
    double scaled = (double)value * 1000.0;
    long mv = (long)((scaled >= 0.0) ? (scaled + 0.5) : (scaled - 0.5));
    long ip = mv / 1000;
    long fp = mv % 1000;

    if (fp < 0) {
        fp = -fp;
    }
    if (mv < 0 && ip == 0) {
        (void)str_printf(out, cap, "-%ld.%03ld", ip, fp);
    } else {
        (void)str_printf(out, cap, "%ld.%03ld", ip, fp);
    }
}

static float value_as_float(const gateway_value_t *v)
{
    if (v == NULL) {
        return 0.0f;
    }
    if (v->value.type == VAR_INT32) {
        return (float)v->value.value.i32;
    }
    if (v->value.type == VAR_FLOAT32) {
        return v->value.value.f32;
    }
    return 0.0f;
}

static void print_values(cmd_ctx_t *ctx, const gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;
    static const char *q[] = { "good", "bad", "stale", "init" };
    bool any = false;

    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        const gateway_value_t *val = (const gateway_value_t *)item.value;
        const char *qual;
        char text[24];

        if (val == NULL) {
            continue;
        }
        qual = (val->qual <= GATEWAY_Q_NOT_INIT) ? q[val->qual] : "?";
        fmt_value(value_as_float(val), text, sizeof(text));
        cmd_printf(ctx, "    %-16s %12s  %-5s ts=%u%s\n", item.key, text, qual,
                   (unsigned)val->ts, val->dirty ? " *" : "");
        any = true;
    }
    if (!any) {
        cmd_printf(ctx, "    %s: no values\n", dev->base.id);
    }
}

/* 遍历主站/设备，打印匹配的设备 */
static void print_devs(cmd_ctx_t *ctx, const char *dev_id)
{
    uint32_t i;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        cmd_printf(ctx, "[%s] %s %s devs=%u\n", m->id, m->link.base.protocol,
                   m->link.opened ? "open" : "closed",
                   (unsigned)vec_size(&m->devs));
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gateway_dev_t *d = (const gateway_dev_t *)vec_at(&m->devs, k);

            if (d == NULL) {
                continue;
            }
            if (dev_id != NULL && strcmp(d->base.id, dev_id) != 0) {
                continue;
            }
            cmd_printf(ctx, "  [%s] %s polls=%u err=%u values=%u\n", d->base.id,
                       d->online ? "online" : "offline", (unsigned)d->polls,
                       (unsigned)d->errors, (unsigned)d->value_count);
            print_values(ctx, d);
        }
    }
}

static int gateway_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char abuf[128];
    char *argv[4];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 4);
    const char *sub = (argc >= 1) ? argv[0] : NULL;
    const char *arg = (argc >= 2) ? argv[1] : NULL;
    char buf[768];
    int rc;

    if (sub == NULL || str_icmp(sub, "status")) {
        (void)gateway_status(buf, sizeof(buf));
        cmd_printf(ctx, "%s\n", buf);
        return 0;
    }

    if (str_icmp(sub, "load")) {
        (void)gateway_master_close_all();
        rc = gateway_load();
        if (rc == GATEWAY_OK || rc == GATEWAY_ERR_MODEL) {
            cmd_printf(ctx, "gw: loaded %u masters, %u models%s\n",
                       (unsigned)gateway_master_count(),
                       (unsigned)gateway_model_count(),
                       (rc == GATEWAY_OK) ? "" : " (some models missing)");
        } else {
            cmd_printf(ctx, "gw: load failed (%d)\n", rc);
            return -1;
        }
        (void)gateway_master_open_all();
        return 0;
    }

    if (str_icmp(sub, "poll")) {
        if (!gateway_loaded()) {
            cmd_printf(ctx, "gw: not loaded (gw load)\n");
            return -1;
        }
        if (gateway_master_open_all() != GATEWAY_OK) {
            cmd_printf(ctx, "gw: link open failed\n");
            return -1;
        }
        rc = gateway_poll_once(arg);
        if (rc < 0) {
            cmd_printf(ctx, "gw: poll failed (%d)\n", rc);
            return -1;
        }
        print_devs(ctx, arg);
        return 0;
    }

    if (str_icmp(sub, "dump")) {
        print_devs(ctx, arg);
        return 0;
    }

    if (str_icmp(sub, "report")) {
        bool all = (arg != NULL && str_icmp(arg, "all"));

        if (!master_is_online()) {
            cmd_printf(ctx, "gw: master offline, data kept dirty\n");
            return -1;
        }
        rc = gateway_report(all);
        cmd_printf(ctx, "gw: reported %d dev\n", rc);
        return (rc >= 0) ? 0 : -1;
    }

    if (str_icmp(sub, "start")) {
        rc = gateway_start();
        cmd_printf(ctx, "gw: %s (%d)\n",
                   (rc == GATEWAY_OK) ? "started" : "failed", rc);
        return (rc == GATEWAY_OK) ? 0 : -1;
    }

    if (str_icmp(sub, "stop")) {
        gateway_stop();
        cmd_printf(ctx, "gw: stopped\n");
        return 0;
    }

    cmd_printf(ctx, "usage: gw status|load [dir]|poll [dev]|dump [dev]|"
                    "report [all]|start|stop\n");
    return -1;
}

static const cmd_t s_gateway_def = {
    "gw", "gateway: status/load/poll/dump/report/start/stop",
    gateway_cmd_handler, NULL, NULL, NULL, NULL
};

int gateway_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (cmd_register(&s_gateway_def) == 0) ? 0 : -1;
}
