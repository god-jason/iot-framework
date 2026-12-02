/*
 * gateway_dev.c - 设备封装（实体 + 值表）
 *
 * 设备存放在所属主站的 devs（vec_t<gateway_dev_t>）里；
 * 值表 map 的 value 是 gateway_value_t*，由本文件分配/释放。
 */

#include "gateway_dev.h"
#include "gateway_master.h"
#include "gateway.h"

#include "ros.h"
#include "strconv.h"
#include "strings.h"
#include "var.h"

#include <string.h>

/* ============================== 小工具 ============================== */

static const char *v_obj_str(const var_t *obj, const char *key)
{
    const var_t *v = var_object_get(obj, key);

    return (v != NULL && v->type == VAR_STRING) ? v->value.s : NULL;
}

static double v_obj_num(const var_t *obj, const char *key, double def)
{
    const var_t *v = var_object_get(obj, key);

    if (v == NULL) {
        return def;
    }
    switch (v->type) {
    case VAR_INT32:
        return (double)v->value.i32;
    case VAR_UINT32:
        return (double)v->value.u32;
    case VAR_FLOAT32:
        return (double)v->value.f32;
    case VAR_FLOAT64:
        return v->value.f64;
    case VAR_INT16:
        return (double)v->value.i16;
    case VAR_UINT16:
        return (double)v->value.u16;
    default:
        return def;
    }
}

static bool v_obj_bool(const var_t *obj, const char *key, bool def)
{
    const var_t *v = var_object_get(obj, key);

    if (v != NULL && v->type == VAR_BOOL) {
        return v->value.b;
    }
    return def;
}

/* "1" / "0x02" / "H0012" 等地址写法（前缀只表示寄存器类型） */
static uint8_t parse_addr(const char *s)
{
    uint32_t v = 0U;

    s = str_skip_ws(s);
    if (s == NULL) {
        return 1U;
    }
    if (*s == 'H' || *s == 'h' || *s == 'I' || *s == 'i' ||
        *s == 'C' || *s == 'c' || *s == 'D' || *s == 'd') {
        s++;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        uint32_t acc = 0U;

        s += 2;
        while (*s != '\0') {
            char c = *s++;

            if (c >= '0' && c <= '9') {
                acc = acc * 16U + (uint32_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                acc = acc * 16U + (uint32_t)(c - 'a') + 10U;
            } else if (c >= 'A' && c <= 'F') {
                acc = acc * 16U + (uint32_t)(c - 'A') + 10U;
            } else {
                return 1U;
            }
        }
        return (uint8_t)acc;
    }
    if (!strconv_to_uint(s, &v)) {
        return 1U;
    }
    return (uint8_t)v;
}

/* ============================== 值表 ============================== */

static void value_free(void *p)
{
    if (p != NULL) {
        var_free(&((gateway_value_t *)p)->value);
        ros_mem_free(p);
    }
}

static gateway_value_t *value_new(uint8_t qual)
{
    gateway_value_t *v = (gateway_value_t *)ros_mem_calloc(1U, sizeof(gateway_value_t));

    if (v != NULL) {
        var_init(&v->value);
        v->qual = qual;
    }
    return v;
}

static gateway_value_t *gateway_dev_value_impl(gateway_dev_t *dev, const char *key)
{
    if (dev == NULL || key == NULL) {
        return NULL;
    }
    return (gateway_value_t *)map_get_ptr(&dev->values, key);
}

gateway_value_t * gateway_dev_value(gateway_dev_t *dev, const char *key)
{
    return gateway_dev_value_impl(dev, key);
}

static gateway_value_t *gateway_dev_value_ensure_impl(gateway_dev_t *dev, const char *key)
{
    gateway_value_t *v;

    if (dev == NULL || key == NULL) {
        return NULL;
    }
    v = (gateway_value_t *)map_get_ptr(&dev->values, key);
    if (v != NULL) {
        return v;
    }
    v = value_new(GATEWAY_Q_NOT_INIT);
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

gateway_value_t * gateway_dev_value_ensure(gateway_dev_t *dev, const char *key)
{
    return gateway_dev_value_ensure_impl(dev, key);
}

static bool value_equals(const gateway_value_t *val, float v)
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

static void gateway_dev_value_update_impl(gateway_dev_t *dev, const gateway_property_t *prop, float v,
                         uint32_t ts)
{
    gateway_value_t *val;
    bool changed;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val == NULL) {
        return;
    }

    if (prop->precision == 0U) {
        int32_t iv = (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));

        changed = (val->qual != GATEWAY_Q_GOOD) || !value_equals(val, (float)iv);
        var_set_int32(&val->value, iv);
    } else {
        changed = (val->qual != GATEWAY_Q_GOOD) || !value_equals(val, v);
        var_set_float32(&val->value, v);
    }
    val->ts = ts;
    val->qual = GATEWAY_Q_GOOD;
    if (changed) {
        val->dirty = true;
    }
}

void gateway_dev_value_update(gateway_dev_t *dev, const gateway_property_t *prop, float v,
                         uint32_t ts)
{
    gateway_dev_value_update_impl(dev, prop, v, ts);
}

static void gateway_dev_value_set_bad_impl(gateway_dev_t *dev, const gateway_property_t *prop)
{
    gateway_value_t *val;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val != NULL) {
        val->qual = GATEWAY_Q_BAD;
    }
}

void gateway_dev_value_set_bad(gateway_dev_t *dev, const gateway_property_t *prop)
{
    gateway_dev_value_set_bad_impl(dev, prop);
}

static void gateway_dev_values_mark_bad_impl(gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL) {
        return;
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        if (item.value != NULL) {
            ((gateway_value_t *)item.value)->qual = GATEWAY_Q_BAD;
        }
    }
}

void gateway_dev_values_mark_bad(gateway_dev_t *dev)
{
    gateway_dev_values_mark_bad_impl(dev);
}

/* ============================== 设备表 ============================== */

static gateway_dev_t *gateway_dev_add_impl(gateway_master_t *m, const var_t *obj)
{
    gateway_dev_t dev;
    const char *s;
    gateway_dev_t *slot;

    if (m == NULL || obj == NULL) {
        return NULL;
    }
    memset(&dev, 0, sizeof(dev));

    s = v_obj_str(obj, "id");
    if (s == NULL) {
        return NULL;
    }
    str_copy(dev.id, sizeof(dev.id), s);

    s = v_obj_str(obj, "name");
    str_copy(dev.name, sizeof(dev.name), (s != NULL) ? s : dev.id);
    s = v_obj_str(obj, "sn");
    str_copy(dev.sn, sizeof(dev.sn), (s != NULL) ? s : "");
    s = v_obj_str(obj, "product_id");
    str_copy(dev.product_id, sizeof(dev.product_id), (s != NULL) ? s : "");

    dev.addr = parse_addr(v_obj_str(obj, "address"));
    dev.disabled = v_obj_bool(obj, "disabled", false);
    dev.period_ms = (uint32_t)v_obj_num(obj, "period_ms", GATEWAY_DEFAULT_PERIOD);
    if (dev.period_ms < 100U) {
        dev.period_ms = 100U;
    }
    dev.master = m;
    if (map_init(&dev.values) != 0) {
        return NULL;
    }
    if (vec_push(&m->devs, &dev) != 0) {
        map_deinit(&dev.values);
        return NULL;
    }
    slot = (gateway_dev_t *)vec_at(&m->devs, vec_size(&m->devs) - 1U);
    return slot;
}

gateway_dev_t * gateway_dev_add(gateway_master_t *m, const var_t *obj)
{
    return gateway_dev_add_impl(m, obj);
}

static int gateway_dev_bind_impl(gateway_dev_t *dev, gateway_model_t *model)
{
    uint32_t i;

    if (dev == NULL || model == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev->model = model;
    if (model->def.refs < 0xFFU) {
        model->def.refs++;
    }
    for (i = 0U; i < vec_size(&model->def.props); i++) {
        const gateway_property_t *pr =
            (const gateway_property_t *)vec_at(&model->def.props, i);

        if (gateway_dev_value_ensure(dev, pr->key) == NULL) {
            return GATEWAY_ERR_LIMIT;
        }
    }
    return GATEWAY_OK;
}

int gateway_dev_bind(gateway_dev_t *dev, gateway_model_t *model)
{
    return gateway_dev_bind_impl(dev, model);
}

static void gateway_dev_clear_impl(gateway_dev_t *dev)
{
    if (dev == NULL) {
        return;
    }
    map_deinit(&dev->values);
    if (dev->model != NULL) {
        gateway_model_release(dev->model);
        dev->model = NULL;
    }
    memset(dev, 0, sizeof(*dev));
}

void gateway_dev_clear(gateway_dev_t *dev)
{
    gateway_dev_clear_impl(dev);
}

static gateway_dev_t *gateway_dev_find_impl(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t *d = (gateway_dev_t *)vec_at(&m->devs, k);

            if (d != NULL && strcmp(d->id, id) == 0) {
                return d;
            }
        }
    }
    return NULL;
}

gateway_dev_t * gateway_dev_find(const char *id)
{
    return gateway_dev_find_impl(id);
}

static uint8_t gateway_dev_online_count_impl(void)
{
    uint32_t i;
    uint8_t n = 0U;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gateway_dev_t *d = (const gateway_dev_t *)vec_at(&m->devs, k);

            if (d != NULL && d->online) {
                n++;
            }
        }
    }
    return n;
}

uint8_t gateway_dev_online_count(void)
{
    return gateway_dev_online_count_impl();
}


