/*
 * gateway_master.c - 主站管理（协议实例 + 设备集合）
 */

#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway.h"

#include "ros.h"
#include "ros_task.h"
#include "ros_sched.h"
#include "ros_mutex.h"
#include "ros_port.h"
#include "ros_wait.h"
#include "modbus_decode.h"
#include "log.h"

#include <string.h>

#define GW_TAG "gw"

static vec_t s_masters;                   /* gateway_master_t* */
static bool  s_ready;

/* 网关总线/设备表串行锁（同任务可重入） */
static ros_mutex_t s_gw_mutex;
static ros_task_t *s_gw_owner;
static uint32_t    s_gw_depth;
static bool        s_gw_lock_ready;

void gateway_lock(void)
{
    ros_task_t *cur = ros_current_task;

    if (cur == NULL) {
        return;
    }
    if (s_gw_owner == cur) {
        s_gw_depth++;
        return;
    }
    if (!s_gw_lock_ready) {
        ros_port_critical_enter();
        if (!s_gw_lock_ready && ros_mutex_init(&s_gw_mutex) == ROS_OK) {
            s_gw_lock_ready = true;
        }
        ros_port_critical_exit();
    }
    if (!s_gw_lock_ready) {
        return;
    }
    (void)ros_mutex_lock(&s_gw_mutex, ROS_TIMEOUT_FOREVER);
    s_gw_owner = cur;
    s_gw_depth = 1U;
}

void gateway_unlock(void)
{
    if (s_gw_owner == NULL || s_gw_owner != ros_current_task) {
        return;
    }
    if (s_gw_depth > 1U) {
        s_gw_depth--;
        return;
    }
    s_gw_depth = 0U;
    s_gw_owner = NULL;
    (void)ros_mutex_unlock(&s_gw_mutex);
}

/* ============================== 采集日志 ============================== */

/* 值转毫单位整数（避免 %f：newlib-nano 下不可用） */
static long gw_float_milli(float f)
{
    double scaled = (double)f * 1000.0;

    return (long)((scaled >= 0.0) ? (scaled + 0.5) : (scaled - 0.5));
}

static long gw_value_milli(const value_t *v)
{
    if (v == NULL) {
        return 0;
    }
    if (v->value.type == VAR_INT32) {
        return (long)v->value.value.i32 * 1000L;
    }
    if (v->value.type == VAR_FLOAT32) {
        return gw_float_milli(v->value.value.f32);
    }
    return 0;
}

/* 采集结果明细：每个属性一行（DEBUG 级；INFO 级保留设备汇总） */
static void gw_log_values(const gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL || g_log_level > LOG_LEVEL_INFO) {
        return;                         /* 等级已关闭：跳过遍历与浮点换算 */
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        const value_t *v = (const value_t *)item.value;
        long m;

        if (v == NULL) {
            continue;
        }
        m = gw_value_milli(v);
        LOG_INFO(GW_TAG, "  %s.%s=%ld.%03ld q=%u%s", dev->base.id, item.key,
              m / 1000L, (m < 0 ? -m : m) % 1000L, (unsigned)v->qual,
              v->dirty ? " *" : "");
    }
}

static void masters_ensure(void)
{
    if (!s_ready) {
        (void)vec_init(&s_masters, (uint32_t)sizeof(gateway_master_t *), 2U);
        s_ready = true;
    }
}

static uint32_t now_sec(void)
{
    uint32_t t = ros_rtc_get_timestamp();

    if (t == 0U) {
        t = ros_tick_get() / 1000U;
    }
    return t;
}

/* ============================== 主站表 ============================== */

uint32_t gateway_master_count(void)
{
    uint32_t n;

    gateway_lock();
    masters_ensure();
    n = vec_size(&s_masters);
    gateway_unlock();
    return n;
}

gateway_master_t *gateway_master_at(uint32_t index)
{
    gateway_master_t **pp;

    gateway_lock();
    masters_ensure();
    pp = (gateway_master_t **)vec_at(&s_masters, index);
    gateway_unlock();
    return (pp != NULL) ? *pp : NULL;
}

gateway_master_t *gateway_master_create(stream_t *io, const char *protocol,
                                        var_t *opts)
{
    const protocol_t *p;
    gateway_master_t *m;
    void *ctx;

    if (protocol == NULL) {
        return NULL;
    }
    p = protocol_find(protocol);
    if (p == NULL) {
        return NULL;
    }
    ctx = protocol_create(protocol, io, opts);
    if (ctx == NULL) {
        return NULL;
    }
    m = (gateway_master_t *)ros_mem_calloc(1U, sizeof(*m));
    if (m == NULL) {
        (void)protocol_destroy(p, ctx);
        return NULL;
    }
    m->proto = p;
    m->ctx = ctx;
    m->io = io;
    if (vec_init(&m->devs, (uint32_t)sizeof(gateway_dev_t *), 4U) != 0) {
        (void)protocol_destroy(p, ctx);
        ros_mem_free(m);
        return NULL;
    }
    masters_ensure();
    if (vec_push(&s_masters, &m) != 0) {
        vec_deinit(&m->devs);
        (void)protocol_destroy(p, ctx);
        ros_mem_free(m);
        return NULL;
    }
    return m;
}

void gateway_master_destroy(gateway_master_t *m)
{
    uint32_t i;

    if (m == NULL) {
        return;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);

        if (pp != NULL && *pp != NULL) {
            gateway_device_unregister((*pp)->base.id);
            gateway_dev_clear(*pp);
            ros_mem_free(*pp);
        }
    }
    vec_deinit(&m->devs);
    if (m->proto != NULL && m->ctx != NULL) {
        (void)protocol_destroy(m->proto, m->ctx);
    }
    masters_ensure();
    for (i = 0U; i < vec_size(&s_masters); i++) {
        gateway_master_t **pp = (gateway_master_t **)vec_at(&s_masters, i);

        if (pp != NULL && *pp == m) {
            (void)vec_remove(&s_masters, i, NULL);
            break;
        }
    }
    ros_mem_free(m);
}

void gateway_master_reset(void)
{
    uint32_t n;

    masters_ensure();
    while ((n = vec_size(&s_masters)) > 0U) {
        gateway_master_t *m = gateway_master_at(n - 1U);

        if (m != NULL) {
            gateway_master_destroy(m);
        } else {
            (void)vec_remove(&s_masters, n - 1U, NULL);
        }
    }
}

/* ============================== 设备挂载 ============================== */

int gateway_master_attach(gateway_master_t *m, const device_t *cfg)
{
    gateway_dev_t *dev;
    int rc;

    if (m == NULL || cfg == NULL || cfg->id[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    if (gateway_dev_find(m, cfg->id) != NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = (gateway_dev_t *)ros_mem_calloc(1U, sizeof(*dev));
    if (dev == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    dev->base = *cfg;
    dev->master = m;
    rc = gateway_dev_init(dev, m);
    if (rc != GATEWAY_OK) {
        ros_mem_free(dev);
        return rc;
    }
    if (vec_push(&m->devs, &dev) != 0) {
        gateway_dev_clear(dev);
        ros_mem_free(dev);
        return GATEWAY_ERR_LIMIT;
    }
    /* 登记到 gateway 的全局设备表（s_devices） */
    rc = gateway_device_register(dev);
    if (rc != GATEWAY_OK) {
        (void)vec_remove(&m->devs, vec_size(&m->devs) - 1U, NULL);
        gateway_dev_clear(dev);
        ros_mem_free(dev);
        return rc;
    }
    return GATEWAY_OK;
}

int gateway_master_detach(gateway_master_t *m, const char *dev_id)
{
    uint32_t i;

    if (m == NULL || dev_id == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);
        gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

        if (d != NULL && strcmp(d->base.id, dev_id) == 0) {
            gateway_device_unregister(d->base.id);
            gateway_dev_clear(d);
            ros_mem_free(d);
            (void)vec_remove(&m->devs, i, NULL);
            return GATEWAY_OK;
        }
    }
    return GATEWAY_ERR_NODEV;
}

/* ============================== 轮询 ============================== */

static uint16_t prop_span(const thing_property_t *p)
{
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        return 1U;
    }
    return modbus_fmt_regs((uint8_t)p->format);
}

static const thing_property_t *find_prop(const thing_model_t *model,
                                         const char *key)
{
    uint32_t i;

    if (model == NULL || key == NULL) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&model->properties); i++) {
        const thing_property_t *p =
            (const thing_property_t *)vec_at(&model->properties, i);

        if (p != NULL && strcmp(p->key, key) == 0) {
            return p;
        }
    }
    return NULL;
}

static void poll_device(gateway_master_t *m, gateway_dev_t *dev)
{
    const vec_t *pollers;
    uint32_t ts = now_sec();
    uint32_t i;
    bool any_ok = false;
    uint32_t period = 0U;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint8_t bits[(GATEWAY_MAX_REGS + 7U) / 8U];

    if (m == NULL || dev == NULL || dev->base.disabled || dev->model == NULL) {
        return;
    }
    dev->polls++;

    pollers = &dev->model->pollers;

    for (i = 0U; i < vec_size(pollers); i++) {
        const thing_poller_t *p =
            (const thing_poller_t *)vec_at(pollers, i);
        uint16_t out_len = 0U;
        uint32_t k;
        int rc;

        if (p == NULL) {
            continue;
        }
        memset(regs, 0, sizeof(regs));
        memset(bits, 0, sizeof(bits));
        rc = protocol_read(m->proto, m->ctx, p->addr, p->reg, p->len,
                           (p->reg == THING_REG_HOLDING ||
                            p->reg == THING_REG_INPUT) ? (void *)regs
                                                       : (void *)bits,
                           &out_len);
        if (rc != PROTOCOL_OK) {
            m->errors++;
            dev->errors++;
            LOG_WARN(GW_TAG, "%s poller %u read failed rc=%d", dev->base.id,
                  (unsigned)i, rc);
            for (k = 0U; k < vec_size(&dev->model->properties); k++) {
                const thing_property_t *pr =
                    (const thing_property_t *)vec_at(&dev->model->properties, k);

                if (pr != NULL && pr->poller == i) {
                    gateway_dev_value_set_bad(dev, pr);
                }
            }
            continue;
        }
        any_ok = true;

        for (k = 0U; k < vec_size(&dev->model->properties); k++) {
            const thing_property_t *pr =
                (const thing_property_t *)vec_at(&dev->model->properties, k);
            float v;

            if (pr == NULL || pr->poller != i) {
                continue;
            }
            if (modbus_property_decode(pr, p->addr, regs, p->len, bits, p->len,
                                       &v) != 0) {
                gateway_dev_value_set_bad(dev, pr);
                continue;
            }
            if (pr->min < pr->max && (v < pr->min || v > pr->max)) {
                gateway_dev_value_update(dev, pr, v, ts);
                gateway_dev_value_set_bad(dev, pr);
                continue;
            }
            gateway_dev_value_update(dev, pr, v, ts);
        }
    }

    if (!any_ok) {
        dev->fail++;
        gateway_dev_values_mark_bad(dev);
        dev->online = false;
        LOG_WARN(GW_TAG, "%s addr=%u offline (fail=%u errors=%u)",
              dev->base.id, (unsigned)dev->base.address,
              (unsigned)dev->fail, (unsigned)dev->errors);
        goto backoff;
    }
    dev->fail = 0U;
    dev->online = true;
    dev->last_ok = ros_tick_get();
    period = dev->base.interval;

    LOG_INFO(GW_TAG, "%s addr=%u online polls=%u errors=%u values=%u",
          dev->base.id, (unsigned)dev->base.address,
          (unsigned)dev->polls, (unsigned)dev->errors,
          (unsigned)dev->value_count);
    gw_log_values(dev);

backoff:
    if (!dev->online) {
        period = (uint32_t)dev->base.interval
                 << ((dev->fail > 4U) ? 4U : dev->fail);
        if (period > (uint32_t)dev->base.interval * 16U) {
            period = (uint32_t)dev->base.interval * 16U;
        }
    }
    dev->next_due = ros_tick_get() + period;
}

int gateway_master_poll(gateway_master_t *m, const char *dev_id)
{
    gateway_dev_t *dev;

    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (dev_id == NULL) {
        return gateway_master_poll_all(m);
    }
    gateway_lock();
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL) {
        gateway_unlock();
        return GATEWAY_ERR_NODEV;
    }
    poll_device(m, dev);
    gateway_unlock();
    return GATEWAY_OK;
}

int gateway_master_poll_dev(gateway_master_t *m, struct gateway_device *dev)
{
    if (m == NULL || dev == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_lock();
    poll_device(m, dev);
    gateway_unlock();
    return GATEWAY_OK;
}

int gateway_master_poll_all(gateway_master_t *m)
{
    uint32_t i;

    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_lock();
    m->polls++;
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);

        if (pp != NULL && *pp != NULL) {
            poll_device(m, *pp);
        }
    }
    gateway_unlock();
    return GATEWAY_OK;
}

/* ============================== 单属性读写 ============================== */

static int gateway_master_read_locked(gateway_master_t *m, const char *dev_id,
                                      const char *key, var_t *value)
{
    gateway_dev_t *dev;
    const thing_property_t *p;
    uint16_t span;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint8_t bits[(GATEWAY_MAX_REGS + 7U) / 8U];
    uint16_t out_len = 0U;
    float v = 0.0f;
    value_t *slot;
    int rc;

    if (m == NULL || dev_id == NULL || key == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL || dev->model == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    p = find_prop(dev->model, key);
    if (p == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    span = prop_span(p);
    if (span == 0U || span > GATEWAY_MAX_REGS) {
        return GATEWAY_ERR_PARAM;
    }
    memset(regs, 0, sizeof(regs));
    memset(bits, 0, sizeof(bits));
    rc = protocol_read(m->proto, m->ctx, p->address, (uint16_t)p->register_type,
                       span,
                       (p->register_type == THING_REG_HOLDING ||
                        p->register_type == THING_REG_INPUT) ? (void *)regs
                                                             : (void *)bits,
                       &out_len);
    if (rc != PROTOCOL_OK) {
        m->errors++;
        dev->errors++;
        return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
    }
    if (modbus_property_decode(p, p->address, regs, span, bits, span, &v) != 0) {
        return GATEWAY_ERR_JSON;
    }
    gateway_dev_value_update(dev, p, v, now_sec());
    slot = gateway_dev_value(dev, key);
    if (slot == NULL) {
        return GATEWAY_ERR_IO;
    }
    {
        long mv = gw_float_milli(v);

        LOG_DEBUG(GW_TAG, "%s.%s read=%ld.%03ld", dev->base.id, key,
              mv / 1000L, (mv < 0 ? -mv : mv) % 1000L);
    }
    if (value != NULL) {
        *value = slot->value;
    }
    return GATEWAY_OK;
}

static int gateway_master_write_locked(gateway_master_t *m, const char *dev_id,
                                       const char *key, const var_t *value)
{
    gateway_dev_t *dev;
    const thing_property_t *p;
    uint16_t span;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint16_t len;
    float f = 0.0f;
    int rc;

    if (m == NULL || dev_id == NULL || key == NULL || value == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL || dev->model == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    p = find_prop(dev->model, key);
    if (p == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    if (p->register_type != THING_REG_HOLDING) {
        return GATEWAY_ERR_PARAM;
    }
    if (value->type == VAR_INT32) {
        f = (float)value->value.i32;
    } else if (value->type == VAR_FLOAT32) {
        f = value->value.f32;
    } else {
        return GATEWAY_ERR_PARAM;
    }
    span = prop_span(p);
    if (span == 0U || span > GATEWAY_MAX_REGS) {
        return GATEWAY_ERR_PARAM;
    }
    memset(regs, 0, sizeof(regs));
    /* 位属性按读改写处理，保留同一寄存器中的其它位 */
    if (p->bit >= 1U) {
        uint16_t out_len = 0U;

        rc = protocol_read(m->proto, m->ctx, p->address, THING_REG_HOLDING,
                           span, regs, &out_len);
        if (rc != PROTOCOL_OK) {
            m->errors++;
            dev->errors++;
            return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
        }
    }
    if (modbus_property_encode(p, p->address, f, regs, span, NULL, 0U) != 0) {
        return GATEWAY_ERR_PARAM;
    }
    len = (uint16_t)(span * 2U);
    rc = protocol_write(m->proto, m->ctx, p->address, THING_REG_HOLDING,
                        regs, &len);
    if (rc != PROTOCOL_OK) {
        m->errors++;
        dev->errors++;
        return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
    }
    gateway_dev_value_update(dev, p, f, now_sec());
    {
        long mv = gw_float_milli(f);

        LOG_INFO(GW_TAG, "%s.%s write=%ld.%03ld ok", dev->base.id, key,
              mv / 1000L, (mv < 0 ? -mv : mv) % 1000L);
    }
    return GATEWAY_OK;
}

int gateway_master_read(gateway_master_t *m, const char *dev_id,
                        const char *key, var_t *value)
{
    int rc;

    gateway_lock();
    rc = gateway_master_read_locked(m, dev_id, key, value);
    gateway_unlock();
    return rc;
}

int gateway_master_write(gateway_master_t *m, const char *dev_id,
                         const char *key, const var_t *value)
{
    int rc;

    gateway_lock();
    rc = gateway_master_write_locked(m, dev_id, key, value);
    gateway_unlock();
    return rc;
}
