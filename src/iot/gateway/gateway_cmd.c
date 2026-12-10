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
#include "common.h"
#include "command.h"
#include "master.h"

#include <string.h>
#include <stdio.h>

/* 定点格式化（不依赖 printf 的 %f：newlib-nano 下 %f 不可用） */
/*
 * 把浮点值格式化为 3 位小数的定点文本（四舍五入，负数带符号）。
 * 输出形如 "-1.234"，写入 out（容量 cap，snprintf 保证 NUL 结尾）。
 * 为什么不用 %f：newlib-nano 默认未启用浮点 printf。
 * 边界：先放大 1000 倍再取整，避免直接截断产生末位偏差；
 *       ip==0 且为负（如 -0.5）时必须显式补 '-'，否则符号会丢失。
 */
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
        (void)snprintf(out, cap, "-%ld.%03ld", ip, fp);
    } else {
        (void)snprintf(out, cap, "%ld.%03ld", ip, fp);
    }
}

/*
 * 从 var_t 中提取数值（VAR_INT32 / VAR_FLOAT32）。
 * 其它类型或空指针返回 0.0f：仅用于展示，不报错。
 */
static float value_as_float(const value_t *v)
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

/*
 * 打印设备值表，每行 "key 值 质量 ts [*]"（* 表示 dirty）。
 * 质量数组 q[] 与 VALUE_Q_* 枚举顺序一一对应，越界值回退为 "?"。
 * 值表为空时输出 "no values"，便于区分“无属性”与“属性全被过滤”。
 */
static void print_values(cmd_ctx_t *ctx, const gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;
    static const char *q[] = { "good", "bad", "stale", "init" };
    bool any = false;

    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        const value_t *val = (const value_t *)item.value;
        const char *qual;
        char text[24];

        if (val == NULL) {
            continue;
        }
        qual = (val->qual <= VALUE_Q_NOT_INIT) ? q[val->qual] : "?";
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
/*
 * dev_id 非空时只打印 id 完全匹配的设备；输出顺序与挂载顺序一致。
 * 返回 void，供 dump/poll 子命令复用（只读，不加锁）。
 */
static void print_devs(cmd_ctx_t *ctx, const char *dev_id)
{
    uint32_t i;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        cmd_printf(ctx, "[m%u] %s devs=%u\n", (unsigned)i,
                   (m->proto != NULL) ? m->proto->name : "?",
                   (unsigned)vec_size(&m->devs));
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            const gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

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

/*
 * gw 命令入口：解析子命令并分派。
 * 返回：0 成功 / -1 失败（命令框架据此设置返回码）。
 * 参数 args：子命令之后的部分，最多解析 4 个 token（abuf 128 字节，栈上）。
 * 注意：strcasecmp 返回 0 表示“相等”，故子命令为空时默认执行 status。
 * 内存：buf[768] 用于 status 输出，位于栈上，不做动态分配。
 */
static int gateway_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char abuf[128];
    char *argv[4];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 4);
    const char *sub = (argc >= 1) ? argv[0] : NULL;
    const char *arg = (argc >= 2) ? argv[1] : NULL;
    char buf[768];
    int rc;

    if (sub == NULL || (strcasecmp(sub, "status") == 0)) {
        (void)gateway_status(buf, sizeof(buf));
        cmd_printf(ctx, "%s\n", buf);
        return 0;
    }

    if ((strcasecmp(sub, "load") == 0)) {
        rc = gateway_load();
        if (rc == GATEWAY_OK) {
            cmd_printf(ctx, "gw: loaded %u masters, %u models\n",
                       (unsigned)gateway_master_count(),
                       (unsigned)thing_model_count());
        } else {
            cmd_printf(ctx, "gw: load failed (%d)\n", rc);
            return -1;
        }
        return 0;
    }

    if ((strcasecmp(sub, "poll") == 0)) {
        if (!gateway_loaded()) {
            cmd_printf(ctx, "gw: not loaded (gw load)\n");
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

    if ((strcasecmp(sub, "dump") == 0)) {
        print_devs(ctx, arg);
        return 0;
    }

    if ((strcasecmp(sub, "report") == 0)) {
        bool all = (arg != NULL && (strcasecmp(arg, "all") == 0));

        if (!master_is_online()) {
            cmd_printf(ctx, "gw: master offline, data kept dirty\n");
            return -1;
        }
        rc = gateway_report(all);
        cmd_printf(ctx, "gw: reported %d dev\n", rc);
        return (rc >= 0) ? 0 : -1;
    }

    if ((strcasecmp(sub, "start") == 0)) {
        rc = gateway_start();
        cmd_printf(ctx, "gw: %s (%d)\n",
                   (rc == GATEWAY_OK) ? "started" : "failed", rc);
        return (rc == GATEWAY_OK) ? 0 : -1;
    }

    if ((strcasecmp(sub, "stop") == 0)) {
        rc = gateway_stop();
        cmd_printf(ctx, "gw: %s (%d)\n",
                   (rc == GATEWAY_OK) ? "stopped" : "stop failed", rc);
        return (rc == GATEWAY_OK) ? 0 : -1;
    }

    cmd_printf(ctx, "usage: gw status|load [dir]|poll [dev]|dump [dev]|"
                    "report [all]|start|stop\n");
    return -1;
}

static const cmd_t s_gateway_def = {
    "gw", "gateway: status/load/poll/dump/report/start/stop",
    gateway_cmd_handler, NULL, NULL, NULL, NULL
};

/*
 * 注册 "gw" 调试命令。
 * 返回：0 成功 / -1 注册失败。
 * 用函数内静态 ready 保证只注册一次（幂等），避免重复注册导致命令表冲突。
 */
int gateway_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (cmd_register(&s_gateway_def) == 0) ? 0 : -1;
}
