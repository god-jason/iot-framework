/*
 * gateway_cmd.c - 网关调试命令
 *
 *   gw status            主站/设备/值表概览
 *   gw load [dir]        从 MFS 重新加载主站、设备与物模型
 *   gw sample            写入内置示例 JSON
 *   gw poll [dev]        立即采集一次并打印结果
 *   gw dump [dev]        打印缓存中的值与质量
 *   gw report [all]      立即上报（all = 忽略变化阈值）
 *   gw start / gw stop   启停采集任务
 */

#include "gateway_cmd.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "roshell.h"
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

static void print_values(const gateway_dev_t *dev)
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
        ros_printf("    %-16s %12s  %-5s ts=%u%s\n", item.key, text, qual,
                   (unsigned)val->ts, val->dirty ? " *" : "");
        any = true;
    }
    if (!any) {
        ros_printf("    %s: no values\n", dev->id);
    }
}

/* 遍历主站/设备，打印匹配的设备 */
static void print_devs(const char *dev_id)
{
    uint32_t i;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        ros_printf("[%s] %s %s devs=%u\n", m->id, m->link.protocol,
                   m->link.opened ? "open" : "closed",
                   (unsigned)vec_size(&m->devs));
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gateway_dev_t *d = (const gateway_dev_t *)vec_at(&m->devs, k);

            if (d == NULL) {
                continue;
            }
            if (dev_id != NULL && strcmp(d->id, dev_id) != 0) {
                continue;
            }
            ros_printf("  [%s] %s polls=%u err=%u values=%u\n", d->id,
                       d->online ? "online" : "offline", (unsigned)d->polls,
                       (unsigned)d->errors, (unsigned)d->value_count);
            print_values(d);
        }
    }
}

static const char *arg_at(int argc, char **argv, int idx)
{
    return (idx < argc) ? argv[idx] : NULL;
}

static int gateway_cmd_handler(roshell_t *rs, int argc, char **argv,
                          const rs_args_parsed_t *parsed, void *user)
{
    const char *sub = arg_at(argc, argv, 1);
    const char *arg = arg_at(argc, argv, 2);
    char buf[768];
    int rc;

    (void)rs;
    (void)parsed;
    (void)user;

    if (sub == NULL || str_icmp(sub, "status")) {
        (void)gateway_status(buf, sizeof(buf));
        ros_puts(buf);
        return 0;
    }

    if (str_icmp(sub, "sample")) {
        rc = gateway_write_sample();
        ros_printf("gw: sample %s (%d)\n",
                   (rc == GATEWAY_OK) ? "written" : "failed", rc);
        return (rc == GATEWAY_OK) ? 0 : -1;
    }

    if (str_icmp(sub, "load")) {
        (void)gateway_init(arg);                /* arg 为目录，可为 NULL */
        gateway_master_close_all();
        rc = gateway_load();
        if (rc == GATEWAY_OK || rc == GATEWAY_ERR_MODEL) {
            ros_printf("gw: loaded %u masters, %u models%s\n",
                       (unsigned)gateway_master_count(),
                       (unsigned)gateway_model_count(),
                       (rc == GATEWAY_OK) ? "" : " (some models missing)");
        } else {
            ros_printf("gw: load failed (%d)\n", rc);
            return -1;
        }
        (void)gateway_master_open_all();
        return 0;
    }

    if (str_icmp(sub, "poll")) {
        if (!gateway_loaded()) {
            ros_puts("gw: not loaded (gw load | gw sample)");
            return -1;
        }
        if (gateway_master_open_all() != GATEWAY_OK) {
            ros_puts("gw: link open failed");
            return -1;
        }
        rc = gateway_poll_once(arg);
        if (rc < 0) {
            ros_printf("gw: poll failed (%d)\n", rc);
            return -1;
        }
        print_devs(arg);
        return 0;
    }

    if (str_icmp(sub, "dump")) {
        print_devs(arg);
        return 0;
    }

    if (str_icmp(sub, "report")) {
        bool all = (arg != NULL && str_icmp(arg, "all"));

        if (!master_is_online()) {
            ros_puts("gw: master offline, data kept dirty");
            return -1;
        }
        rc = gateway_report(all);
        ros_printf("gw: reported %d dev\n", rc);
        return (rc >= 0) ? 0 : -1;
    }

    if (str_icmp(sub, "start")) {
        rc = gateway_start();
        ros_printf("gw: %s (%d)\n", (rc == GATEWAY_OK) ? "started" : "failed", rc);
        return (rc == GATEWAY_OK) ? 0 : -1;
    }

    if (str_icmp(sub, "stop")) {
        gateway_stop();
        ros_puts("gw: stopped");
        return 0;
    }

    ros_puts("usage: gw status|load [dir]|sample|poll [dev]|dump [dev]|"
             "report [all]|start|stop");
    return -1;
}

static const rs_cmd_t s_gateway_def = {
    "gw", "gateway: status/load/sample/poll/dump/report/start/stop",
    NULL, NULL, NULL, 0U, gateway_cmd_handler, NULL, NULL, NULL, NULL
};

int gateway_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (rs_cmd_register(&s_gateway_def) == 0) ? 0 : -1;
}
