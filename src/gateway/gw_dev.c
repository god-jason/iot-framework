/*
 * gw_dev.c - 设备封装（实体 + 值表）
 *
 * 设备存放在所属主站的 devs（vec_t<gw_dev_t>）里；
 * 值表 map 的 value 是 gw_value_t*，由本文件分配/释放。
 */

#include "gw_dev.h"
#include "gw_master.h"
#include "gateway.h"

#include "ros.h"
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
    if (!str_parse_uint(s, &v)) {
        return 1U;
    }
    return (uint8_t)v;
}

/* ============================== 值表 ============================== */

static void value_free(void *p)
{
    if (p != NULL) {
        var_free(&((gw_value_t *)p)->value);
        ros_mem_free(p);
    }
}

static gw_value_t *value_new(uint8_t qual)
{
    gw_value_t *v = (gw_value_t *)ros_mem_calloc(1U, sizeof(gw_value_t));

    if (v != NULL) {
        var_init(&v->value);
        v->qual = qual;
    }
    return v;
}

gw_value_t *gw_dev_value(gw_dev_t *dev, const char *key)
{
    if (dev == NULL || key == NULL) {
        return NULL;
    }
    return (gw_value_t *)map_get_ptr(&dev->values, key);
}

gw_value_t *gw_dev_value_ensure(gw_dev_t *dev, const char *key)
{
    gw_value_t *v;

    if (dev == NULL || key == NULL) {
        return NULL;
    }
    v = (gw_value_t *)map_get_ptr(&dev->values, key);
    if (v != NULL) {
        return v;
    }
    v = value_new(GW_Q_NOT_INIT);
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

static bool value_equals(const gw_value_t *val, float v)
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

void gw_dev_value_update(gw_dev_t *dev, const gw_property_t *prop, float v,
                         uint32_t ts)
{
    gw_value_t *val;
    bool changed;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gw_dev_value_ensure(dev, prop->key);
    if (val == NULL) {
        return;
    }

    if (prop->precision == 0U) {
        int32_t iv = (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));

        changed = (val->qual != GW_Q_GOOD) || !value_equals(val, (float)iv);
        var_set_int32(&val->value, iv);
    } else {
        changed = (val->qual != GW_Q_GOOD) || !value_equals(val, v);
        var_set_float32(&val->value, v);
    }
    val->ts = ts;
    val->qual = GW_Q_GOOD;
    if (changed) {
        val->dirty = true;
    }
}

void gw_dev_value_set_bad(gw_dev_t *dev, const gw_property_t *prop)
{
    gw_value_t *val;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gw_dev_value_ensure(dev, prop->key);
    if (val != NULL) {
        val->qual = GW_Q_BAD;
    }
}

void gw_dev_values_mark_bad(gw_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL) {
        return;
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        if (item.value != NULL) {
            ((gw_value_t *)item.value)->qual = GW_Q_BAD;
        }
    }
}

/* ============================== 设备表 ============================== */

gw_dev_t *gw_dev_add(struct gw_master *m, const var_t *obj)
{
    gw_dev_t dev;
    const char *s;
    gw_dev_t *slot;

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
    s = v_obj_str(obj, "model_id");
    str_copy(dev.model_id, sizeof(dev.model_id), (s != NULL) ? s : "");

    dev.addr = parse_addr(v_obj_str(obj, "address"));
    dev.disabled = v_obj_bool(obj, "disabled", false);
    dev.period_ms = (uint32_t)v_obj_num(obj, "period_ms", GW_DEFAULT_PERIOD);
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
    slot = (gw_dev_t *)vec_at(&m->devs, vec_size(&m->devs) - 1U);
    return slot;
}

int gw_dev_bind(gw_dev_t *dev, gw_model_t *model)
{
    uint32_t i;

    if (dev == NULL || model == NULL) {
        return GW_ERR_PARAM;
    }
    dev->model = model;
    if (model->refs < 0xFFU) {
        model->refs++;
    }
    for (i = 0U; i < vec_size(&model->props); i++) {
        const gw_property_t *pr =
            (const gw_property_t *)vec_at(&model->props, i);

        if (gw_dev_value_ensure(dev, pr->key) == NULL) {
            return GW_ERR_LIMIT;
        }
    }
    return GW_OK;
}

void gw_dev_clear(gw_dev_t *dev)
{
    if (dev == NULL) {
        return;
    }
    map_deinit(&dev->values);
    if (dev->model != NULL) {
        gw_model_release(dev->model);
        dev->model = NULL;
    }
    memset(dev, 0, sizeof(*dev));
}

gw_dev_t *gw_dev_find(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gw_dev_t *d = (gw_dev_t *)vec_at(&m->devs, k);

            if (d != NULL && strcmp(d->id, id) == 0) {
                return d;
            }
        }
    }
    return NULL;
}

uint8_t gw_dev_online_count(void)
{
    uint32_t i;
    uint8_t n = 0U;

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            const gw_dev_t *d = (const gw_dev_t *)vec_at(&m->devs, k);

            if (d != NULL && d->online) {
                n++;
            }
        }
    }
    return n;
}
