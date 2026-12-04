/*
 * gateway.c - 采集网关主入口（全局单例，无 ctx）
 *
 * 负责：配置目录/上报参数、加载流程、采集任务、状态查询。
 */

#include "gateway.h"

#include "ros.h"
#include "strings.h"

#include <string.h>

/* ============================== 单例状态 ============================== */

static char     s_dir[GATEWAY_PATH_MAX];
static uint32_t s_report_period_ms;
static uint8_t  s_report_max_points;
static bool     s_inited;
static bool     s_loaded;

static ros_task_t *s_task;
static volatile bool s_stop;
static uint32_t s_report_at;

const char *gateway_dir(void)
{
    return s_dir;
}

uint32_t gateway_report_period_ms(void)
{
    return s_report_period_ms;
}

void gateway_set_report_period(uint32_t ms)
{
    if (ms >= 1000U) {
        s_report_period_ms = ms;
    }
}

uint8_t gateway_report_max_points(void)
{
    return s_report_max_points;
}

void gateway_set_report_max_points(uint8_t n)
{
    if (n > 0U && n <= 100U) {
        s_report_max_points = n;
    }
}

bool gateway_loaded(void)
{
    return s_loaded;
}

/* ============================== Loader 状态 ============================== */

static gateway_links_loader_fn   s_links_loader;
static void                     *s_links_user;
static gateway_devices_loader_fn s_devices_loader;
static void                     *s_devices_user;

/* ============================== 生命周期 ============================== */

static int gateway_init_impl(const gateway_config_t *cfg)
{
    const char *dir = (cfg != NULL) ? cfg->dir : NULL;

    gateway_master_reset();
    str_copy(s_dir, sizeof(s_dir),
             (dir != NULL && dir[0] != '\0') ? dir : GATEWAY_DEFAULT_DIR);
    s_report_period_ms = GATEWAY_DEFAULT_REPORT;
    s_report_max_points = GATEWAY_REPORT_MAX_POINTS;
    s_loaded = false;
    s_inited = true;

    if (cfg != NULL) {
        s_links_loader   = cfg->links_loader;
        s_links_user     = cfg->links_user;
        s_devices_loader = cfg->devices_loader;
        s_devices_user   = cfg->devices_user;
    } else {
        s_links_loader = NULL;
        s_devices_loader = NULL;
        s_links_user = s_devices_user = NULL;
    }

    gateway_uplink_attach();
    return GATEWAY_OK;
}

int gateway_init(const gateway_config_t *cfg)
{
    return gateway_init_impl(cfg);
}

static int gateway_load_impl(void)
{
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    gateway_master_reset();

    if (s_links_loader != NULL) {
        int rc = s_links_loader(s_links_user);

        if (rc != GATEWAY_OK) {
            return (rc < 0) ? rc : GATEWAY_ERR_LIMIT;
        }
    }
    if (s_devices_loader != NULL) {
        int rc = s_devices_loader(s_devices_user);

        if (rc != GATEWAY_OK) {
            return (rc < 0) ? rc : GATEWAY_ERR_LIMIT;
        }
    }
    s_loaded = true;
    return GATEWAY_OK;
}

int gateway_load(void)
{
    return gateway_load_impl();
}

/* ============================== 采集任务 ============================== */

static bool poll_due_devices(void)
{
    uint32_t now = ros_tick_get();
    uint32_t i;
    bool any = false;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gateway_dev_t *d =
                (const gateway_dev_t *)vec_at(&m->devs, k);

            if (d == NULL || d->base.disabled) {
                continue;
            }
            if ((int32_t)(now - d->next_due) >= 0) {
                (void)gateway_master_poll(m, d->base.id);
                any = true;
            }
        }
    }
    return any;
}

static void gateway_task_entry(void *arg)
{
    (void)arg;

    while (!s_stop) {
        if (!poll_due_devices()) {
            ros_sleep_ms(10U);
        }
        if ((int32_t)(ros_tick_get() - s_report_at) >= 0) {
            s_report_at = ros_tick_get() + gateway_report_period_ms();
            (void)gateway_uplink_report(false);
        }
    }
    s_task = NULL;
    ros_task_exit();
}

static int gateway_start_impl(void)
{
    int rc;

    if (!s_loaded) {
        rc = gateway_load();
        if (rc != GATEWAY_OK) {
            return rc;
        }
    }
    gateway_uplink_attach();
    if (s_task != NULL) {
        return GATEWAY_OK;
    }
    s_stop = false;
    s_report_at = ros_tick_get() + gateway_report_period_ms();
    s_task = ros_task_create_dynamic("gateway", 6U, gateway_task_entry, NULL,
                                     3072U);
    return (s_task != NULL) ? GATEWAY_OK : GATEWAY_ERR_IO;
}

int gateway_start(void)
{
    return gateway_start_impl();
}

void gateway_stop(void)
{
    int i;

    s_stop = true;
    for (i = 0; i < 50 && s_task != NULL; i++) {
        ros_sleep_ms(10U);
    }
}

static int gateway_task_start_impl(void)
{
    return gateway_start();
}

int gateway_task_start(void)
{
    return gateway_task_start_impl();
}

void gateway_task_stop(void)
{
    gateway_stop();
}

/* ============================== 便捷封装 ============================== */

int gateway_poll_once(const char *dev_id)
{
    uint32_t i;
    int ok = 0;

    if (gateway_master_count() == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    if (dev_id != NULL) {
        gateway_dev_t *dev = gateway_dev_find_global(dev_id);

        if (dev == NULL) {
            return GATEWAY_ERR_NODEV;
        }
        (void)gateway_dev_poll(dev);
        return dev->online ? 1 : 0;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m == NULL) {
            continue;
        }
        (void)gateway_master_poll_all(m);
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gateway_dev_t *d =
                (const gateway_dev_t *)vec_at(&m->devs, k);

            if (d != NULL && d->online) {
                ok++;
            }
        }
    }
    return ok;
}

int gateway_report(bool force)
{
    return gateway_uplink_report(force);
}

void gateway_mark_dirty(const char *dev_id, bool force)
{
    uint32_t i;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t *dev = (gateway_dev_t *)vec_at(&m->devs, k);
            map_iter_t it;
            map_item_t item;

            if (dev == NULL) {
                continue;
            }
            if (dev_id != NULL && strcmp(dev->base.id, dev_id) != 0) {
                continue;
            }
            map_iter_begin(&dev->values, &it);
            while (map_iter_next(&it, &item)) {
                value_t *val = (value_t *)item.value;

                if (val == NULL) {
                    continue;
                }
                if (force || val->qual == VALUE_Q_GOOD) {
                    val->dirty = true;
                }
            }
        }
    }
}

const gateway_dev_t *gateway_find_dev(const char *id)
{
    return gateway_dev_find_global(id);
}

uint8_t gateway_online_count(void)
{
    return gateway_dev_online_count();
}

int gateway_status(char *buf, uint32_t cap)
{
    int n;
    uint32_t i;

    if (buf == NULL || cap == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    n = str_printf(buf, cap,
                   "gateway: dir=%s masters=%u models=%u online=%u\n",
                   gateway_dir(), (unsigned)gateway_master_count(),
                   (unsigned)thing_model_count(),
                   (unsigned)gateway_dev_online_count());
    if (n < 0) {
        return n;
    }
    for (i = 0U; i < gateway_master_count() && (uint32_t)n < cap; i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;
        int x;

        if (m == NULL) {
            continue;
        }
        x = str_printf(buf + n, cap - (uint32_t)n,
                       "  [m%u] %s devs=%u polls=%u err=%u\n",
                       (unsigned)i,
                       (m->proto != NULL) ? m->proto->name : "?",
                       (unsigned)vec_size(&m->devs), (unsigned)m->polls,
                       (unsigned)m->errors);
        if (x < 0) {
            break;
        }
        n += x;
        for (k = 0U; k < vec_size(&m->devs) && (uint32_t)n < cap; k++) {
            const gateway_dev_t *d =
                (const gateway_dev_t *)vec_at(&m->devs, k);
            int y;

            if (d == NULL) {
                continue;
            }
            y = str_printf(buf + n, cap - (uint32_t)n,
                           "       %-12s product=%-12s addr=%u values=%u "
                           "polls=%u err=%u %s\n",
                           d->base.id, d->base.product_id,
                           (unsigned)d->base.address,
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
