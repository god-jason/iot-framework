/*
 * gw_thing.c - 物模型全局池（map: model_id -> gw_model_t*）+ 属性解码
 *
 * 模型内容用 vec_t 动态存放（pollers / props），设备只持有指针；
 * 同一 model_id 只解析一份，refs 归零时从池中删除。
 */

#include "gw_thing.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "map.h"
#include "var.h"
#include "var_json.h"

#include <string.h>

/* 全局模型池（单例） */
static map_t s_models;
static bool s_models_ready;

static void models_ensure(void)
{
    if (!s_models_ready) {
        (void)map_init(&s_models);
        s_models_ready = true;
    }
}

/* ============================== 基础解析 ============================== */

/* "123" / "0x7B" / "H0012" / "I3"（前缀只表示寄存器类型，这里忽略） */
static int parse_addr(const char *s, uint16_t *out)
{
    uint32_t v = 0U;

    s = str_skip_ws(s);
    if (s == NULL) {
        return -1;
    }
    if (*s == 'H' || *s == 'h' || *s == 'I' || *s == 'i' ||
        *s == 'C' || *s == 'c' || *s == 'D' || *s == 'd') {
        s++;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (*s == '\0') {
            return -1;
        }
        while (*s != '\0') {
            uint32_t d;
            char c = *s++;

            if (c >= '0' && c <= '9') {
                d = (uint32_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (uint32_t)(c - 'a') + 10U;
            } else if (c >= 'A' && c <= 'F') {
                d = (uint32_t)(c - 'A') + 10U;
            } else {
                return -1;
            }
            v = v * 16U + d;
            if (v > 0xFFFFU) {
                return -1;
            }
        }
    } else if (!str_parse_uint(s, &v) || v > 0xFFFFU) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

static uint8_t parse_reg(const char *s)
{
    if (s == NULL) {
        return GW_REG_HOLDING;
    }
    if (str_icmp(s, "coil")) {
        return GW_REG_COIL;
    }
    if (str_icmp(s, "discrete_input") || str_icmp(s, "discrete")) {
        return GW_REG_DISCRETE;
    }
    if (str_icmp(s, "input_register") || str_icmp(s, "input")) {
        return GW_REG_INPUT;
    }
    return GW_REG_HOLDING;
}

static uint8_t parse_fmt(const char *s)
{
    if (s == NULL) {
        return GW_FMT_U16;
    }
    if (str_icmp(s, "int16")) {
        return GW_FMT_I16;
    }
    if (str_icmp(s, "uint32")) {
        return GW_FMT_U32;
    }
    if (str_icmp(s, "int32")) {
        return GW_FMT_I32;
    }
    if (str_icmp(s, "float32") || str_icmp(s, "float")) {
        return GW_FMT_F32;
    }
    if (str_icmp(s, "float64") || str_icmp(s, "double")) {
        return GW_FMT_F64;
    }
    if (str_icmp(s, "uint8")) {
        return GW_FMT_U8;
    }
    if (str_icmp(s, "int8")) {
        return GW_FMT_I8;
    }
    if (str_icmp(s, "bcd")) {
        return GW_FMT_BCD;
    }
    return GW_FMT_U16;
}

uint16_t gw_thing_fmt_regs(uint8_t fmt)
{
    switch (fmt) {
    case GW_FMT_U32:
    case GW_FMT_I32:
    case GW_FMT_F32:
        return 2U;
    case GW_FMT_F64:
        return 4U;
    default:
        return 1U;
    }
}

/* ============================== 轮询器合并 ============================== */

static int poller_has(const gw_model_t *m, uint8_t reg, uint16_t a, uint16_t n)
{
    uint32_t i;

    for (i = 0U; i < vec_size(&m->pollers); i++) {
        const gw_poller_t *p = (const gw_poller_t *)vec_at(&m->pollers, i);

        if (p->reg == reg && a >= p->addr &&
            (uint32_t)a + n <= (uint32_t)p->addr + p->len) {
            return (int)i;
        }
    }
    return -1;
}

/* 未声明 pollers 时，按属性地址自动合并成最少的读请求 */
static int poller_add_for(gw_model_t *m, uint8_t reg, uint16_t a, uint16_t n)
{
    uint32_t i;

    if (n == 0U || n > GW_MAX_REGS) {
        return -1;
    }
    for (i = 0U; i < vec_size(&m->pollers); i++) {
        gw_poller_t *p = (gw_poller_t *)vec_at(&m->pollers, i);

        if (p->reg != reg) {
            continue;
        }
        if (a >= p->addr && (uint32_t)a + n <= (uint32_t)p->addr + p->len) {
            return (int)i;
        }
        if (p->addr >= a && (uint32_t)p->addr + p->len <= (uint32_t)a + n &&
            n <= GW_MAX_REGS) {
            p->addr = a;
            p->len = n;
            return (int)i;
        }
        if (a >= p->addr && (uint32_t)a <= (uint32_t)p->addr + p->len &&
            (uint32_t)a + n <= (uint32_t)p->addr + GW_MAX_REGS) {
            p->len = (uint16_t)((uint32_t)a + n - p->addr);
            return (int)i;
        }
    }
    {
        gw_poller_t np;

        np.reg = reg;
        np.addr = a;
        np.len = n;
        if (vec_push(&m->pollers, &np) != 0) {
            return -1;
        }
        return (int)(vec_size(&m->pollers) - 1U);
    }
}

/* ============================== 模型池 ============================== */

gw_model_t *gw_model_find(const char *model_id)
{
    models_ensure();
    if (model_id == NULL) {
        return NULL;
    }
    return (gw_model_t *)map_get_ptr(&s_models, model_id);
}

uint32_t gw_model_count(void)
{
    models_ensure();
    return map_size(&s_models);
}

static void model_free(void *p)
{
    gw_model_t *m = (gw_model_t *)p;

    if (m == NULL) {
        return;
    }
    vec_deinit(&m->pollers);
    vec_deinit(&m->props);
    ros_mem_free(m);
}

void gw_model_release(gw_model_t *model)
{
    if (model == NULL) {
        return;
    }
    if (model->refs > 0U) {
        model->refs--;
    }
    if (model->refs == 0U) {
        /* map_remove 只删节点，模型本体由这里释放 */
        (void)map_remove(&s_models, model->id);
        model_free(model);
    }
}

void gw_model_reset(void)
{
    map_iter_t it;
    map_item_t item;

    models_ensure();
    map_iter_begin(&s_models, &it);
    while (map_iter_next(&it, &item)) {
        model_free(item.value);
    }
    map_deinit(&s_models);
    (void)map_init(&s_models);
}

/* ============================== 模型解析 ============================== */

static double v_num(const var_t *v, double def)
{
    if (v == NULL) {
        return def;
    }
    switch (v->type) {
    case VAR_BOOL:
        return v->value.b ? 1.0 : 0.0;
    case VAR_INT8:
        return (double)v->value.i8;
    case VAR_UINT8:
        return (double)v->value.u8;
    case VAR_INT16:
        return (double)v->value.i16;
    case VAR_UINT16:
        return (double)v->value.u16;
    case VAR_INT32:
        return (double)v->value.i32;
    case VAR_UINT32:
        return (double)v->value.u32;
    case VAR_INT64:
        return (double)v->value.i64;
    case VAR_UINT64:
        return (double)v->value.u64;
    case VAR_FLOAT32:
        return (double)v->value.f32;
    case VAR_FLOAT64:
        return v->value.f64;
    default:
        return def;
    }
}

static const char *v_obj_str(const var_t *obj, const char *key)
{
    const var_t *v = var_object_get(obj, key);

    return (v != NULL && v->type == VAR_STRING) ? v->value.s : NULL;
}

static double v_obj_num(const var_t *obj, const char *key, double def)
{
    return v_num(var_object_get(obj, key), def);
}

static bool v_obj_bool(const var_t *obj, const char *key, bool def)
{
    const var_t *v = var_object_get(obj, key);

    if (v != NULL && v->type == VAR_BOOL) {
        return v->value.b;
    }
    if (v != NULL && (v->type == VAR_INT32 || v->type == VAR_FLOAT32)) {
        return v_num(v, 0.0) != 0.0;
    }
    return def;
}

static uint32_t v_len(const var_t *arr)
{
    return (arr != NULL && arr->type == VAR_ARRAY) ? var_array_size(arr) : 0U;
}

static const var_t *v_at(const var_t *arr, uint32_t i)
{
    return (arr != NULL && arr->type == VAR_ARRAY) ? var_array_get(arr, i) : NULL;
}

gw_model_t *gw_model_load(const char *model_id, const char *json, uint32_t len)
{
    char *sb;
    var_t root;
    const var_t *props;
    const var_t *pollers;
    gw_model_t *m;
    uint32_t i;

    if (model_id == NULL || json == NULL || len == 0U) {
        return NULL;
    }
    sb = (char *)ros_mem_malloc(GW_JSON_MAX);
    if (sb == NULL) {
        return NULL;
    }
    if (!var_from_json_ex(json, &root, sb, GW_JSON_MAX)) {
        ros_mem_free(sb);
        return NULL;
    }
    models_ensure();

    m = gw_model_find(model_id);
    if (m == NULL) {
        m = (gw_model_t *)ros_mem_calloc(1U, sizeof(gw_model_t));
        if (m == NULL) {
            var_free(&root);
            ros_mem_free(sb);
            return NULL;
        }
        str_copy(m->id, sizeof(m->id), model_id);
        if (vec_init(&m->pollers, sizeof(gw_poller_t), 4U) != 0 ||
            vec_init(&m->props, sizeof(gw_property_t), 8U) != 0) {
            model_free(m);
            var_free(&root);
            ros_mem_free(sb);
            return NULL;
        }
        if (!map_put(&s_models, model_id, m)) {
            model_free(m);
            var_free(&root);
            ros_mem_free(sb);
            return NULL;
        }
    } else {
        /* 重新解析：保留 refs，清空旧内容 */
        vec_clear(&m->pollers);
        vec_clear(&m->props);
    }

    {
        const char *p = v_obj_str(&root, "protocol");

        str_copy(m->protocol, sizeof(m->protocol), (p != NULL) ? p : "modbus");
    }

    pollers = var_object_get(&root, "pollers");
    for (i = 0U; i < v_len(pollers); i++) {
        const var_t *it = v_at(pollers, i);
        gw_poller_t np;
        uint16_t addr = 0U;

        np.reg = parse_reg(v_obj_str(it, "register"));
        (void)parse_addr(v_obj_str(it, "address"), &addr);
        np.addr = addr;
        np.len = (uint16_t)v_obj_num(it, "length", 1);
        if (np.len == 0U || np.len > GW_MAX_REGS) {
            np.len = 1U;
        }
        if (vec_push(&m->pollers, &np) != 0) {
            break;
        }
    }

    props = var_object_get(&root, "properties");
    for (i = 0U; i < v_len(props); i++) {
        const var_t *it = v_at(props, i);
        gw_property_t pr;
        const char *key = v_obj_str(it, "key");
        uint16_t addr = 0U;
        uint16_t regs;
        int pi;

        if (key == NULL || key[0] == '\0') {
            continue;
        }
        memset(&pr, 0, sizeof(pr));
        str_copy(pr.key, sizeof(pr.key), key);
        pr.reg = parse_reg(v_obj_str(it, "register"));
        (void)parse_addr(v_obj_str(it, "address"), &addr);
        pr.addr = addr;
        pr.fmt = parse_fmt(v_obj_str(it, "format"));
        pr.le = v_obj_bool(it, "little_endian", false);
        pr.rate = (float)v_obj_num(it, "rate", 1.0);
        if (pr.rate == 0.0f) {
            pr.rate = 1.0f;
        }
        pr.correct = (float)v_obj_num(it, "correct", 0.0);
        pr.bit = (uint8_t)v_obj_num(it, "bit", 0);
        pr.precision = (uint8_t)v_obj_num(it, "precision", 0);
        if (pr.precision > 6U) {
            pr.precision = 6U;
        }
        if (var_object_get(it, "min") != NULL &&
            var_object_get(it, "max") != NULL) {
            pr.min = (float)v_obj_num(it, "min", 0.0);
            pr.max = (float)v_obj_num(it, "max", 0.0);
            pr.has_range = (pr.min < pr.max);
        }

        regs = gw_thing_fmt_regs(pr.fmt);
        pi = poller_has(m, pr.reg, pr.addr, regs);
        if (pi < 0) {
            pi = poller_add_for(m, pr.reg, pr.addr, regs);
        }
        if (pi < 0) {
            break;
        }
        pr.poller = (uint16_t)pi;
        if (vec_push(&m->props, &pr) != 0) {
            break;
        }
    }

    var_free(&root);
    ros_mem_free(sb);
    return m;
}

/* ============================== 属性解码 ============================== */

static float decode_bcd(uint16_t r)
{
    float v = 0.0f;

    v += (float)((r >> 12) & 0x0FU) * 1000.0f;
    v += (float)((r >> 8) & 0x0FU) * 100.0f;
    v += (float)((r >> 4) & 0x0FU) * 10.0f;
    v += (float)(r & 0x0FU);
    return v;
}

int gw_point_decode(const gw_property_t *prop, const gw_poller_t *poller,
                    const uint16_t *regs, uint16_t nregs, float *out)
{
    uint16_t off;
    uint16_t need;
    uint32_t u32 = 0U;
    float v;
    uint16_t u16;

    if (prop == NULL || poller == NULL || regs == NULL || out == NULL) {
        return -1;
    }
    if (prop->addr < poller->addr) {
        return -1;
    }
    off = (uint16_t)(prop->addr - poller->addr);
    need = gw_thing_fmt_regs(prop->fmt);
    if ((uint32_t)off + need > nregs) {
        return -1;
    }

    switch (prop->fmt) {
    case GW_FMT_U16:
    case GW_FMT_U8:
        u16 = regs[off];
        if (prop->le) {
            u16 = (uint16_t)((u16 >> 8) | (u16 << 8));
        }
        v = (float)u16;
        break;
    case GW_FMT_I16:
    case GW_FMT_I8:
        u16 = regs[off];
        if (prop->le) {
            u16 = (uint16_t)((u16 >> 8) | (u16 << 8));
        }
        v = (float)(int16_t)u16;
        break;
    case GW_FMT_BCD:
        v = decode_bcd(regs[off]);
        break;
    case GW_FMT_U32:
    case GW_FMT_I32:
    case GW_FMT_F32: {
        uint16_t a = regs[off];
        uint16_t b = regs[off + 1U];

        u32 = prop->le ? (((uint32_t)b << 16) | a) : (((uint32_t)a << 16) | b);
        if (prop->fmt == GW_FMT_F32) {
            memcpy(&v, &u32, sizeof(v));
        } else if (prop->fmt == GW_FMT_I32) {
            v = (float)(int32_t)u32;
        } else {
            v = (float)u32;
        }
        break;
    }
    case GW_FMT_F64: {
        uint64_t u64;
        double d;

        if (prop->le) {
            u64 = ((uint64_t)regs[off] << 48) |
                  ((uint64_t)regs[off + 1U] << 32) |
                  ((uint64_t)regs[off + 2U] << 16) | (uint64_t)regs[off + 3U];
        } else {
            u64 = ((uint64_t)regs[off + 3U] << 48) |
                  ((uint64_t)regs[off + 2U] << 32) |
                  ((uint64_t)regs[off + 1U] << 16) | (uint64_t)regs[off];
        }
        memcpy(&d, &u64, sizeof(d));
        v = (float)d;
        break;
    }
    default:
        return -2;
    }

    if (prop->bit >= 1U) {
        uint32_t raw = (prop->fmt == GW_FMT_U32 || prop->fmt == GW_FMT_I32 ||
                        prop->fmt == GW_FMT_F32)
                           ? u32
                           : (uint32_t)regs[off];

        *out = (float)((raw >> (prop->bit - 1U)) & 1U);
        return 0;
    }

    *out = v * prop->rate + prop->correct;
    return 0;
}
