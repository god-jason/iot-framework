/*
 * gateway_dev.c - 设备封装（实体 + 值表）
 */

#include "gateway_dev.h"
#include "gateway.h"

#include "ros.h"

#include <string.h>

/* ============================== 值表 ============================== */

static void value_free(void *p)
{
    if (p != NULL) {
        var_free(&((value_t *)p)->value);
        ros_mem_free(p);
    }
}

static value_t *value_new(uint8_t qual)
{
    value_t *v = (value_t *)ros_mem_calloc(1U, sizeof(value_t));

    if (v != NULL) {
        var_init(&v->value);
        v->qual = qual;
    }
    return v;
}

value_t *gateway_dev_value(gateway_dev_t *dev, const char *key)
{
    if (dev == NULL || key == NULL) {
        return NULL;
    }
    return (value_t *)map_get_ptr(&dev->values, key);
}

value_t *gateway_dev_value_ensure(gateway_dev_t *dev, const char *key)
{
    value_t *v;

    if (dev == NULL || key == NULL) {
        return NULL;
    }
    v = (value_t *)map_get_ptr(&dev->values, key);
    if (v != NULL) {
        return v;
    }
    v = value_new(VALUE_Q_NOT_INIT);
    if (v == NULL) {
        return NULL;
    }
    if (!map_put(&dev->values, key, v)) {
        value_free(v);
        return NULL;
    }
    dev->value_count++;
    return v;
}

static bool value_equals(const value_t *val, float v)
{
    switch (val->value.type) {
    case VAR_INT32:
        return ((float)val->value.value.i32 == v);
    case VAR_FLOAT32:
        return (val->value.value.f32 == v);
    default:
        return false;
    }
}

void gateway_dev_value_update(gateway_dev_t *dev, const thing_property_t *prop,
                              float v, uint32_t ts)
{
    value_t *val;
    bool changed;
    bool is_float;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val == NULL) {
        return;
    }
    /* 浮点格式必须保留小数；其余按 precision 决定存整数还是浮点 */
    is_float = (prop->format == THING_FMT_F32 ||
                prop->format == THING_FMT_F64 ||
                prop->precision > 0U);
    if (!is_float) {
        int32_t iv = (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));

        changed = (val->qual != VALUE_Q_GOOD) || !value_equals(val, (float)iv);
        var_set_int32(&val->value, iv);
    } else {
        changed = (val->qual != VALUE_Q_GOOD) || !value_equals(val, v);
        var_set_float32(&val->value, v);
    }
    val->ts = ts;
    val->qual = VALUE_Q_GOOD;
    if (changed) {
        val->dirty = true;
    }
}

void gateway_dev_value_set_bad(gateway_dev_t *dev, const thing_property_t *prop)
{
    value_t *val;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val != NULL) {
        val->qual = VALUE_Q_BAD;
    }
}

void gateway_dev_values_mark_bad(gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL) {
        return;
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        if (item.value != NULL) {
            ((value_t *)item.value)->qual = VALUE_Q_BAD;
        }
    }
}

/* ============================== 设备 ============================== */

int gateway_dev_init(gateway_dev_t *dev, gateway_master_t *master)
{
    uint32_t i;

    if (dev == NULL || master == NULL || dev->base.id[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    dev->master = master;
    dev->online = false;
    dev->fail = 0U;
    dev->polls = 0U;
    dev->errors = 0U;
    dev->next_due = 0U;
    dev->last_ok = 0U;
    dev->value_count = 0U;
    if (map_init(&dev->values) != 0) {
        return GATEWAY_ERR_LIMIT;
    }
    dev->model = thing_model_find(dev->base.product_id);
    if (dev->model == NULL) {
        return GATEWAY_OK;              /* 允许暂时缺少物模型，后续重新加载 */
    }
    if (protocol_normalize(master->proto, dev->model) != PROTOCOL_OK) {
        return GATEWAY_ERR_MODEL;
    }
    for (i = 0U; i < vec_size(&dev->model->properties); i++) {
        const thing_property_t *pr =
            (const thing_property_t *)vec_at(&dev->model->properties, i);

        if (pr != NULL && gateway_dev_value_ensure(dev, pr->key) == NULL) {
            return GATEWAY_ERR_LIMIT;
        }
    }
    return GATEWAY_OK;
}

int gateway_dev_load(vec_t *devices)
{
    gateway_master_t *m;
    uint32_t i;

    if (devices == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    m = gateway_master_at(0U);
    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(devices); i++) {
        const device_t *cfg = (const device_t *)vec_at(devices, i);
        int rc;

        if (cfg == NULL) {
            continue;
        }
        rc = gateway_master_attach(m, cfg);
        if (rc != GATEWAY_OK) {
            return rc;
        }
    }
    return GATEWAY_OK;
}

gateway_dev_t *gateway_dev_find(gateway_master_t *m, const char *id)
{
    uint32_t i;

    if (m == NULL || id == NULL) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);
        gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

        if (d != NULL && strcmp(d->base.id, id) == 0) {
            return d;
        }
    }
    return NULL;
}

gateway_dev_t *gateway_dev_find_global(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_dev_t *d = gateway_dev_find(gateway_master_at(i), id);

        if (d != NULL) {
            return d;
        }
    }
    return NULL;
}

int gateway_dev_poll(gateway_dev_t *dev)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_poll(dev->master, dev->base.id);
}

int gateway_dev_read(gateway_dev_t *dev, const char *key, var_t *value)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_read(dev->master, dev->base.id, key, value);
}

int gateway_dev_write(gateway_dev_t *dev, const char *key, const var_t *value)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_write(dev->master, dev->base.id, key, value);
}

void gateway_dev_clear(gateway_dev_t *dev)
{
    if (dev == NULL) {
        return;
    }
    map_deinit(&dev->values);
    dev->model = NULL;
    dev->master = NULL;
    dev->value_count = 0U;
}

uint8_t gateway_dev_online_count(void)
{
    uint32_t i;
    uint32_t k;
    uint8_t n = 0U;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            const gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

            if (d != NULL && d->online) {
                n++;
            }
        }
    }
    return n;
}
