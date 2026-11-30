/*
 * gw_poll.c - 采集调度（全局单例，遍历主站/设备）
 */

#include "gw_poll.h"
#include "gw_master.h"
#include "gateway.h"
#include "gw_uplink.h"

#include "ros.h"
#include "strings.h"

#include <string.h>

static ros_task_t *s_task;
static volatile bool s_stop;
static uint32_t s_report_at;

static uint32_t now_sec(void)
{
    uint32_t t = ros_rtc_get_timestamp();

    if (t == 0U) {
        t = ros_tick_get() / 1000U;
    }
    return t;
}

/* ============================== 单设备采集 ============================== */

void gw_poll_device(gw_dev_t *dev)
{
    const gw_model_t *m;
    gw_master_t *master;
    uint16_t regs[GW_MAX_REGS];
    uint8_t bits[(GW_MAX_REGS + 7U) / 8U];
    uint32_t ts = now_sec();
    uint32_t i;
    bool any_ok = false;
    uint32_t period;

    if (dev == NULL || dev->disabled || dev->model == NULL) {
        return;
    }
    m = dev->model;
    master = dev->master;
    if (master == NULL) {
        return;
    }
    dev->polls++;

    for (i = 0U; i < vec_size(&m->pollers); i++) {
        const gw_poller_t *p = (const gw_poller_t *)vec_at(&m->pollers, i);
        uint32_t k;
        int rc;

        if (p == NULL) {
            continue;
        }
        memset(regs, 0, sizeof(regs));
        memset(bits, 0, sizeof(bits));
        rc = gw_master_read(master, dev->addr, p->reg, p->addr, p->len, regs,
                            bits);
        if (rc != 0) {
            master->errors++;
            dev->errors++;
            for (k = 0U; k < vec_size(&m->props); k++) {
                const gw_property_t *pr =
                    (const gw_property_t *)vec_at(&m->props, k);

                if (pr != NULL && pr->poller == i) {
                    gw_dev_value_set_bad(dev, pr);
                }
            }
            continue;
        }
        any_ok = true;

        for (k = 0U; k < vec_size(&m->props); k++) {
            const gw_property_t *pr = (const gw_property_t *)vec_at(&m->props, k);
            float v;

            if (pr == NULL || pr->poller != i) {
                continue;
            }
            if (pr->reg == GW_REG_COIL || pr->reg == GW_REG_DISCRETE) {
                uint16_t bit = (uint16_t)(pr->addr - p->addr);

                if ((bit >> 3) >= sizeof(bits)) {
                    gw_dev_value_set_bad(dev, pr);
                    continue;
                }
                v = (float)((bits[bit >> 3] >> (bit & 7U)) & 1U);
                gw_dev_value_update(dev, pr, v, ts);
                continue;
            }
            if (gw_point_decode(pr, p, regs, p->len, &v) != 0) {
                gw_dev_value_set_bad(dev, pr);
                continue;
            }
            if (pr->has_range && (v < pr->min || v > pr->max)) {
                gw_dev_value_update(dev, pr, v, ts);
                gw_dev_value_set_bad(dev, pr);
                continue;
            }
            gw_dev_value_update(dev, pr, v, ts);
        }
    }

    if (!any_ok) {
        dev->fail++;
        gw_dev_values_mark_bad(dev);
        dev->online = false;
        period = dev->period_ms << ((dev->fail > 4U) ? 4U : dev->fail);
        if (period > dev->period_ms * 16U) {
            period = dev->period_ms * 16U;
        }
    } else {
        dev->fail = 0U;
        dev->online = true;
        dev->last_ok = ros_tick_get();
        period = dev->period_ms;
    }
    dev->next_due = ros_tick_get() + period;
}

/* ============================== 遍历 ============================== */

int gw_poll_run(const char *dev_id)
{
    uint32_t i;
    int ok = 0;
    bool found = false;

    if (gw_master_count() == 0U) {
        return GW_ERR_PARAM;
    }
    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        m->polls++;
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gw_dev_t *dev = (gw_dev_t *)vec_at(&m->devs, k);

            if (dev == NULL) {
                continue;
            }
            if (dev_id != NULL && strcmp(dev->id, dev_id) != 0) {
                continue;
            }
            found = true;
            gw_poll_device(dev);
            if (dev->online) {
                ok++;
            }
        }
    }
    return found ? ok : GW_ERR_NODEV;
}

void gw_poll_mark_dirty(const char *dev_id, bool force)
{
    uint32_t i;

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gw_dev_t *dev = (gw_dev_t *)vec_at(&m->devs, k);
            map_iter_t it;
            map_item_t item;

            if (dev == NULL) {
                continue;
            }
            if (dev_id != NULL && strcmp(dev->id, dev_id) != 0) {
                continue;
            }
            map_iter_begin(&dev->values, &it);
            while (map_iter_next(&it, &item)) {
                gw_value_t *val = (gw_value_t *)item.value;

                if (val == NULL) {
                    continue;
                }
                if (force || val->qual == GW_Q_GOOD) {
                    val->dirty = true;
                }
            }
        }
    }
}

/* ============================== 调度任务 ============================== */

static void gw_task_entry(void *arg)
{
    (void)arg;

    while (!s_stop) {
        uint32_t now = ros_tick_get();
        uint32_t i;

        for (i = 0U; i < gw_master_count(); i++) {
            gw_master_t *m = gw_master_at(i);
            uint32_t k;

            if (m == NULL) {
                continue;
            }
            for (k = 0U; k < vec_size(&m->devs); k++) {
                gw_dev_t *dev = (gw_dev_t *)vec_at(&m->devs, k);

                if (dev == NULL || dev->disabled) {
                    continue;
                }
                if ((int32_t)(now - dev->next_due) >= 0) {
                    gw_poll_device(dev);
                }
            }
        }
        if ((int32_t)(now - s_report_at) >= 0) {
            s_report_at = now + gw_report_period_ms();
            (void)gw_uplink_report(false);
        }
        ros_sleep_ms(50U);
    }
    s_task = NULL;
    ros_task_exit();
}

int gw_poll_task_start(void)
{
    if (s_task != NULL) {
        return GW_OK;
    }
    s_stop = false;
    s_report_at = ros_tick_get() + gw_report_period_ms();
    s_task = ros_task_create_dynamic("gw_poll", 6U, gw_task_entry, NULL, 3072U);
    return (s_task != NULL) ? GW_OK : GW_ERR_IO;
}

void gw_poll_task_stop(void)
{
    int i;

    s_stop = true;
    for (i = 0; i < 50 && s_task != NULL; i++) {
        ros_sleep_ms(10U);
    }
}

/* ============================== 状态输出 ============================== */

int gw_poll_status(char *buf, uint32_t cap)
{
    int n;
    uint32_t i;
    uint32_t devs = 0U;
    uint32_t values = 0U;

    if (buf == NULL || cap == 0U) {
        return GW_ERR_PARAM;
    }
    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        devs += vec_size(&m->devs);
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gw_dev_t *d = (const gw_dev_t *)vec_at(&m->devs, k);

            if (d != NULL) {
                values += d->value_count;
            }
        }
    }
    n = str_printf(buf, cap,
                   "gateway: dir=%s masters=%u models=%u devs=%u values=%u "
                   "online=%u\n",
                   gw_dir(), (unsigned)gw_master_count(),
                   (unsigned)gw_model_count(), (unsigned)devs,
                   (unsigned)values, (unsigned)gw_dev_online_count());

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;
        int x;

        if (m == NULL || (uint32_t)n >= cap) {
            continue;
        }
        x = str_printf(buf + n, cap - (uint32_t)n,
                       "  [m%u] %-10s %-9s devs=%u polls=%u err=%u\n",
                       (unsigned)i, m->id, m->link.protocol,
                       (unsigned)vec_size(&m->devs), (unsigned)m->polls,
                       (unsigned)m->errors);
        if (x < 0) {
            break;
        }
        n += x;
        for (k = 0U; k < vec_size(&m->devs) && (uint32_t)n < cap; k++) {
            const gw_dev_t *d = (const gw_dev_t *)vec_at(&m->devs, k);
            int y;

            if (d == NULL) {
                continue;
            }
            y = str_printf(buf + n, cap - (uint32_t)n,
                           "       %-12s model=%-12s addr=%u values=%u "
                           "polls=%u err=%u %s\n",
                           d->id, d->model_id, (unsigned)d->addr,
                           (unsigned)d->value_count, (unsigned)d->polls,
                           (unsigned)d->errors,
                           d->online ? "online" : "offline");
            if (y < 0) {
                break;
            }
            n += y;
        }
    }
    return n;
}
