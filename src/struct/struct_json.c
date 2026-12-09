/*
 * struct_json.c - 结构体 <-> JSON 直接互转（基于 src/json）
 *
 * 序列化：按描述表递归调用 json_out_*，直接写紧凑 JSON；
 * 反序列化：json_in 流式回调，按描述表把值写入结构体。
 * 不构造中间 JSON 树；含 vec 字段时按其长度扩容。
 */

#include "struct_internal.h"
#include "json_in.h"
#include "json_out.h"

#include "ros_mem.h"
#include "string_stream.h"
#include "strconv.h"
#include "strings.h"

#include <string.h>

/* json_in 字符串/键解码缓冲 */
#ifndef ST_STR_SCRATCH
#define ST_STR_SCRATCH 256U
#endif

/* ============================== 公共工具 ============================== */

/*
 * 把 (-neg, mag) 表示的整数写入目标字段类型，统一做符号/宽度检查。
 * 供字符串整数、JSON 数字、枚举值三处共用。
 */
static int st_store_int(var_e type, char *dst, bool neg, uint64_t mag)
{
    switch (type) {
    case VAR_INT8:
        if (mag > (neg ? 128U : 127U)) return ST_ERR_RANGE;
        *(int8_t *)dst = (int8_t)(neg ? -(int32_t)mag : (int32_t)mag);
        return ST_OK;
    case VAR_UINT8:
        if ((neg && mag != 0U) || mag > UINT8_MAX) return ST_ERR_RANGE;
        *(uint8_t *)dst = (uint8_t)mag;
        return ST_OK;
    case VAR_INT16:
        if (mag > (neg ? 32768U : 32767U)) return ST_ERR_RANGE;
        *(int16_t *)dst = (int16_t)(neg ? -(int32_t)mag : (int32_t)mag);
        return ST_OK;
    case VAR_UINT16:
        if ((neg && mag != 0U) || mag > UINT16_MAX) return ST_ERR_RANGE;
        *(uint16_t *)dst = (uint16_t)mag;
        return ST_OK;
    case VAR_INT32:
        if (neg) {
            if (mag > (uint64_t)INT32_MAX + 1U) return ST_ERR_RANGE;
            *(int32_t *)dst = (mag == (uint64_t)INT32_MAX + 1U)
                              ? INT32_MIN : (int32_t)(-(int64_t)mag);
        } else {
            if (mag > (uint64_t)INT32_MAX) return ST_ERR_RANGE;
            *(int32_t *)dst = (int32_t)mag;
        }
        return ST_OK;
    case VAR_UINT32:
        if ((neg && mag != 0U) || mag > UINT32_MAX) return ST_ERR_RANGE;
        *(uint32_t *)dst = (uint32_t)mag;
        return ST_OK;
    case VAR_INT64:
        if (neg) {
            if (mag > (uint64_t)INT64_MAX + 1U) return ST_ERR_RANGE;
            *(int64_t *)dst = (mag == (uint64_t)INT64_MAX + 1U)
                              ? INT64_MIN : -(int64_t)mag;
        } else {
            if (mag > (uint64_t)INT64_MAX) return ST_ERR_RANGE;
            *(int64_t *)dst = (int64_t)mag;
        }
        return ST_OK;
    case VAR_UINT64:
        if (neg && mag != 0U) return ST_ERR_RANGE;
        *(uint64_t *)dst = mag;
        return ST_OK;
    default:
        return ST_ERR_TYPE;
    }
}

/* ============================== 枚举辅助 ============================== */

#if ST_ENABLE_ENUM

/* 按值查名字；未命中返回 NULL */
static const char *st_enum_name_find(const st_enum_t *tab, int32_t value)
{
    uint16_t i;

    if (tab == NULL) {
        return NULL;
    }
    for (i = 0U; i < tab->count; i++) {
        if (tab->items[i].value == value) {
            return tab->items[i].name;
        }
    }
    return NULL;
}

/* 按名字查值；未命中返回 false */
static bool st_enum_value_find(const st_enum_t *tab, const char *name,
                               int32_t *out)
{
    uint16_t i;

    if (tab == NULL || name == NULL) {
        return false;
    }
    for (i = 0U; i < tab->count; i++) {
        if (strcmp(tab->items[i].name, name) == 0) {
            *out = tab->items[i].value;
            return true;
        }
    }
    return false;
}

/* 按字段类型从内存读出整数（仅枚举允许的宽度） */
static int32_t st_load_int(var_e type, const char *p)
{
    switch (type) {
    case VAR_INT8:   return *(const int8_t *)p;
    case VAR_UINT8:  return *(const uint8_t *)p;
    case VAR_INT16:  return *(const int16_t *)p;
    case VAR_UINT16: return *(const uint16_t *)p;
    case VAR_INT32:  return *(const int32_t *)p;
    case VAR_UINT32: return (int32_t)*(const uint32_t *)p;
    default:         return 0;
    }
}

/* 按字段类型写入整数（仅供枚举名字解析） */
static int sp_store_int(var_e type, char *dst, int32_t v)
{
    bool neg = (v < 0);
    uint64_t mag = neg ? (uint64_t)(-(int64_t)v) : (uint64_t)v;

    return st_store_int(type, dst, neg, mag);
}

/* 未知枚举名：按字段宽度写入最大值（有符号取正最大值） */
static int sp_store_enum_max(var_e type, char *dst)
{
    switch (type) {
    case VAR_INT8:   return st_store_int(type, dst, false, INT8_MAX);
    case VAR_UINT8:  return st_store_int(type, dst, false, UINT8_MAX);
    case VAR_INT16:  return st_store_int(type, dst, false, INT16_MAX);
    case VAR_UINT16: return st_store_int(type, dst, false, UINT16_MAX);
    case VAR_INT32:  return st_store_int(type, dst, false, INT32_MAX);
    case VAR_UINT32: return st_store_int(type, dst, false, UINT32_MAX);
    default:         return ST_ERR_TYPE;
    }
}

#define ST_ENUM_TAB(f, ty) \
    ((((f)->flags & ST_FIELD_ENUM) != 0U && (ty) != VAR_OBJECT) \
         ? (const st_enum_t *)(f)->child : NULL)

#else /* !ST_ENABLE_ENUM */

#define ST_ENUM_TAB(f, ty) NULL

#endif /* ST_ENABLE_ENUM */

/* ============================== 序列化 ============================== */

static int st_write_object(json_out_t *o, const st_desc_t *desc,
                           const void *obj);

static int st_write_scalar(json_out_t *o, const st_enum_t *tab, var_e type,
                           const char *base, uint32_t cap)
{
    /* 枚举：优先输出名字；未命中回退数字 */
#if ST_ENABLE_ENUM
    if (tab != NULL) {
        const char *name = st_enum_name_find(tab, st_load_int(type, base));

        if (name != NULL) {
            return json_out_put_string(o, name) == JSON_OUT_OK
                       ? ST_OK : ST_ERR_IO;
        }
    }
#else
    (void)tab;
#endif
    switch (type) {
    case VAR_BOOL:
        return json_out_put_boolean(o, *(const bool *)base)
                   == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_INT8:
        return json_out_put_int(o, *(const int8_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_UINT8:
        return json_out_put_uint(o, *(const uint8_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_INT16:
        return json_out_put_int(o, *(const int16_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_UINT16:
        return json_out_put_uint(o, *(const uint16_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_INT32:
        return json_out_put_int(o, *(const int32_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_UINT32:
        return json_out_put_uint(o, *(const uint32_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_INT64:
        return json_out_put_int(o, *(const int64_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_UINT64:
        return json_out_put_uint(o, *(const uint64_t *)base) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_FLOAT32:
        return json_out_put_number(o, (double)*(const float *)base)
                   == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_FLOAT64:
        return json_out_put_number(o, *(const double *)base)
                   == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    case VAR_STRING:
        return json_out_put_string_n(o, base, cap) == JSON_OUT_OK
                   ? ST_OK : ST_ERR_IO;
    default:
        return ST_ERR_PARAM;
    }
}

/* 数组字段的元素布局（vec 与定长数组共用） */
typedef struct {
    const char      *elem;
    const st_desc_t *child;
    uint32_t         n;
    uint32_t         stride;
    uint32_t         cap;
} st_array_layout_t;

static int st_array_layout(const st_field_t *f, const char *base,
                           st_array_layout_t *l)
{
    l->child = NULL;
    l->cap = 0U;

    if ((f->flags & ST_FIELD_VEC) != 0U) {
        const vec_t *v = (const vec_t *)base;

        l->n = vec_size(v);
        if (f->elem_type == VAR_OBJECT) {
            l->child = st_field_child(f);
            if (l->child == NULL ||
                (l->n > 0U && v->elem_size != l->child->size)) {
                return ST_ERR_PARAM;
            }
            l->stride = l->child->size;
        } else {
            l->stride = (f->elem_type == VAR_STRING)
                            ? v->elem_size
                            : (uint32_t)st_type_size(f->elem_type);
            if (l->stride == 0U ||
                (l->n > 0U && v->elem_size != l->stride)) {
                return ST_ERR_PARAM;
            }
            if (f->elem_type == VAR_STRING) {
                l->cap = v->elem_size;
            }
        }
        l->elem = (const char *)vec_data(v);
        return ST_OK;
    }

    l->n = f->count;
    if (f->elem_type == VAR_OBJECT) {
        l->child = st_field_child(f);
        if (l->child == NULL || l->child->size == 0U) {
            return ST_ERR_PARAM;
        }
        l->stride = l->child->size;
    } else {
        l->stride = (f->elem_type == VAR_STRING)
                        ? f->elem_size
                        : (uint32_t)st_type_size(f->elem_type);
        if (l->stride == 0U) {
            return ST_ERR_PARAM;
        }
        if (f->elem_type == VAR_STRING) {
            l->cap = f->elem_size;
        }
    }
    l->elem = base;
    return ST_OK;
}

static int st_write_field(json_out_t *o, const st_field_t *f,
                          const void *obj)
{
    const char *base = (const char *)obj + f->offset;
    int rc;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = st_field_child(f);

        if (child == NULL) {
            return ST_ERR_PARAM;
        }
        return st_write_object(o, child, base);
    }

    case VAR_ARRAY: {
        const st_enum_t *etab = ST_ENUM_TAB(f, f->elem_type);
        st_array_layout_t l;
        uint32_t i;

        rc = st_array_layout(f, base, &l);
        if (rc != ST_OK) {
            return rc;
        }
        if (json_out_array_begin(o) != JSON_OUT_OK) {
            return ST_ERR_IO;
        }
        for (i = 0U; i < l.n; i++, l.elem += l.stride) {
            rc = (f->elem_type == VAR_OBJECT)
                     ? st_write_object(o, l.child, l.elem)
                     : st_write_scalar(o, etab, f->elem_type, l.elem, l.cap);
            if (rc != ST_OK) {
                return rc;
            }
        }
        return json_out_array_end(o) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    }

    default:
        return st_write_scalar(o, ST_ENUM_TAB(f, f->type),
                               f->type, base, f->elem_size);
    }
}

static int st_write_object(json_out_t *o, const st_desc_t *desc,
                           const void *obj)
{
    uint16_t i;

    if (desc == NULL || obj == NULL) {
        return ST_ERR_PARAM;
    }
    if (json_out_object_begin(o) != JSON_OUT_OK) {
        return ST_ERR_IO;
    }
    for (i = 0U; i < desc->count; i++) {
        const st_field_t *f = &desc->fields[i];
        int rc;

        if (json_out_put_key(o, f->name) != JSON_OUT_OK) {
            return ST_ERR_IO;
        }
        rc = st_write_field(o, f, obj);
        if (rc != ST_OK) {
            return rc;
        }
    }
    return json_out_object_end(o) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
}

int struct_json_to_stream(const st_desc_t *desc, const void *obj,
                          stream_t *out)
{
    json_out_t o;
    int rc;

    if (desc == NULL || obj == NULL || out == NULL) {
        return ST_ERR_PARAM;
    }
    if (json_out_init(&o, out) != JSON_OUT_OK) {
        return ST_ERR_PARAM;
    }
    rc = st_write_object(&o, desc, obj);
    if (rc != ST_OK) {
        return rc;
    }
    return (json_out_deinit(&o) == JSON_OUT_OK) ? ST_OK : ST_ERR_IO;
}

int struct_json_to_buf(const st_desc_t *desc, const void *obj,
                       char *buf, uint32_t cap)
{
    string_stream_t ss;
    json_out_t o;
    int rc;

    if (desc == NULL || obj == NULL || buf == NULL || cap == 0U) {
        return ST_ERR_PARAM;
    }
    if (string_stream_open_write(&ss, buf, cap) != 0) {
        return ST_ERR_PARAM;
    }
    if (json_out_init(&o, (stream_t *)&ss) != JSON_OUT_OK) {
        return ST_ERR_PARAM;
    }
    rc = st_write_object(&o, desc, obj);
    if (rc != ST_OK) {
        return (rc == ST_ERR_IO) ? ST_ERR_RANGE : rc;
    }
    if (json_out_deinit(&o) != JSON_OUT_OK) {
        return ST_ERR_RANGE;
    }
    return (int)ss.len;
}

char *struct_json_to_text(const st_desc_t *desc, const void *obj)
{
    stream_t io;
    json_out_t o;
    string_stream_t ss;
    uint32_t need = 0U;
    char *text;
    int rc;

    if (desc == NULL || obj == NULL) {
        return NULL;
    }
    /* 第一遍：只统计字节数 */
    io.read = NULL;
    io.write = json_count_write;
    io.close = NULL;
    io.user = &need;
    if (json_out_init(&o, &io) != JSON_OUT_OK) {
        return NULL;
    }
    rc = st_write_object(&o, desc, obj);
    if (rc != ST_OK || json_out_deinit(&o) != JSON_OUT_OK) {
        return NULL;
    }

    /* 第二遍：按精确容量写入 */
    if (need == UINT32_MAX) {
        return NULL;                    /* need + 1 会回绕 */
    }
    text = (char *)ros_mem_malloc(need + 1U);
    if (text == NULL) {
        return NULL;
    }
    if (string_stream_open_write(&ss, text, need + 1U) != 0 ||
        struct_json_to_stream(desc, obj, (stream_t *)&ss) != ST_OK) {
        ros_mem_free(text);
        return NULL;
    }
    return text;
}

/* ============================== 反序列化 ============================== */

enum {
    SP_OBJ = 0U,
    SP_ARR = 1U,
    SP_IGNORE = 2U
};

typedef struct {
    uint8_t           kind;
    const st_desc_t  *desc;   /* SP_OBJ */
    const st_field_t *field;  /* SP_ARR */
    char             *base;
    uint32_t          index;  /* SP_ARR 下一个元素下标 */
} sp_frame_t;

typedef struct {
    const st_desc_t *root;
    void            *obj;
    bool             truncate;
    bool             enum_max;
    int              err;

    sp_frame_t stack[ST_MAX_DEPTH];
    uint32_t   depth;

    const st_field_t *field;   /* 对象中待赋值的成员 */
    bool              pending;

    char             *elem;      /* 当前数组元素地址 */
    const st_desc_t  *elem_desc; /* 元素为结构体时的子表 */
    bool              elem_valid;

    bool root_started;
} sp_ctx_t;

static void sp_set_err(sp_ctx_t *c, int err)
{
    if (c->err == 0) {
        c->err = err;
    }
}

static bool sp_push(sp_ctx_t *c, uint8_t kind, const st_desc_t *desc,
                    const st_field_t *field, char *base)
{
    sp_frame_t *f;

    if (c->depth >= ST_MAX_DEPTH) {
        sp_set_err(c, ST_ERR_DEPTH);
        return false;
    }
    f = &c->stack[c->depth++];
    f->kind = kind;
    f->desc = desc;
    f->field = field;
    f->base = base;
    f->index = 0U;
    return true;
}

static const st_field_t *sp_find(const st_desc_t *desc, const char *key)
{
    uint16_t i;

    for (i = 0U; i < desc->count; i++) {
        if (strcmp(desc->fields[i].name, key) == 0) {
            return &desc->fields[i];
        }
    }
    return NULL;
}

static bool sp_on_object(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0) {
        return false;
    }
    if (c->depth == 0U) {
        if (c->root_started) {
            sp_set_err(c, ST_ERR_TYPE);
            return false;
        }
        c->root_started = true;
        sp_push(c, SP_OBJ, c->root, NULL, (char *)c->obj);
        return c->err == 0;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return c->err == 0;
    }
    if (top->kind == SP_OBJ) {
        const st_field_t *f = c->field;
        const st_desc_t *child;

        c->field = NULL;
        c->pending = false;
        if (f == NULL) {
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return c->err == 0;
        }
        if (f->type != VAR_OBJECT) {
            sp_set_err(c, ST_ERR_TYPE);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return false;
        }
        child = st_field_child(f);
        if (child == NULL) {
            sp_set_err(c, ST_ERR_PARAM);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return false;
        }
        sp_push(c, SP_OBJ, child, NULL, top->base + f->offset);
        return c->err == 0;
    }
    /* 数组元素 */
    if (!c->elem_valid) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return c->err == 0;
    }
    c->elem_valid = false;
    if (c->elem_desc == NULL) {
        sp_set_err(c, ST_ERR_TYPE);
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return false;
    }
    sp_push(c, SP_OBJ, c->elem_desc, NULL, c->elem);
    return c->err == 0;
}

static bool sp_on_array(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0) {
        return false;
    }
    if (c->depth == 0U) {
        sp_set_err(c, ST_ERR_TYPE);         /* 顶层必须是 object */
        return false;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return c->err == 0;
    }
    if (top->kind == SP_OBJ) {
        const st_field_t *f = c->field;

        c->field = NULL;
        c->pending = false;
        if (f == NULL) {
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return c->err == 0;
        }
        if (f->type != VAR_ARRAY) {
            sp_set_err(c, ST_ERR_TYPE);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return false;
        }
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            vec_t *v = (vec_t *)(top->base + f->offset);
            uint16_t esz;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = st_field_child(f);

                esz = (child != NULL) ? child->size : 0U;
            } else {
                esz = st_type_size(f->elem_type);
            }
            if (esz == 0U) {
                sp_set_err(c, ST_ERR_PARAM);
                sp_push(c, SP_IGNORE, NULL, NULL, NULL);
                return false;
            }
            vec_deinit(v);
            if (vec_init(v, esz, 0U) != 0) {
                sp_set_err(c, ST_ERR_PARAM);
                sp_push(c, SP_IGNORE, NULL, NULL, NULL);
                return false;
            }
            sp_push(c, SP_ARR, NULL, f, (char *)v);
            return c->err == 0;
        }
        sp_push(c, SP_ARR, NULL, f, top->base + f->offset);
        return c->err == 0;
    }
    sp_set_err(c, ST_ERR_TYPE);             /* 不支持数组元素再是数组 */
    return false;
}

static bool sp_on_member(void *p, const char *key)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0) {
        return false;
    }
    if (c->depth == 0U) {
        return true;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind != SP_OBJ) {
        return true;                        /* 忽略容器内的键 */
    }
    c->field = sp_find(top->desc, key);
    c->pending = true;
    return true;
}

static bool sp_on_item(void *p, uint32_t index)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;
    const st_field_t *f;
    uint32_t stride;

    if (c->err != 0) {
        return false;
    }
    if (c->depth == 0U) {
        return true;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind != SP_ARR) {
        return true;
    }
    f = top->field;
    top->index++;
    c->elem = NULL;
    c->elem_desc = NULL;
    c->elem_valid = false;

    if ((f->flags & ST_FIELD_VEC) != 0U) {
        vec_t *v = (vec_t *)top->base;

        if (vec_resize(v, index + 1U) != 0) {
            sp_set_err(c, ST_ERR_PARAM);
            return false;
        }
        c->elem = (char *)vec_at(v, index);
        c->elem_valid = (c->elem != NULL);
        if (f->elem_type == VAR_OBJECT) {
            c->elem_desc = st_field_child(f);
            if (c->elem_desc == NULL) {
                sp_set_err(c, ST_ERR_PARAM);
                c->elem_valid = false;
                return false;
            } else if (c->elem_valid && c->elem_desc->defaults_fn != NULL) {
                /* 新元素已由 vec_resize 清零，再套用子类型默认值 */
                c->elem_desc->defaults_fn(c->elem);
            }
        }
        return true;
    }

    if (index >= f->count) {
        sp_set_err(c, ST_ERR_RANGE);
        return false;
    }
    if (f->elem_type == VAR_OBJECT) {
        c->elem_desc = st_field_child(f);
        if (c->elem_desc == NULL || c->elem_desc->size == 0U) {
            sp_set_err(c, ST_ERR_PARAM);
            return false;
        }
        stride = c->elem_desc->size;
    } else {
        stride = (f->elem_type == VAR_STRING)
                     ? f->elem_size
                     : (uint32_t)st_type_size(f->elem_type);
        if (stride == 0U) {
            sp_set_err(c, ST_ERR_PARAM);
            return false;
        }
    }
    c->elem = top->base + (uint32_t)index * stride;
    c->elem_valid = true;
    return true;
}

static bool sp_on_end(sp_ctx_t *c, bool object)
{
    sp_frame_t *top;

    if (c->err != 0) {
        return false;
    }
    if (c->depth == 0U) {
        sp_set_err(c, ST_ERR_PARSE);
        return false;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        c->depth--;
        return true;
    }
    if ((object && top->kind != SP_OBJ) ||
        (!object && top->kind != SP_ARR)) {
        sp_set_err(c, ST_ERR_PARSE);
        return false;
    }
    c->elem_valid = false;
    c->depth--;
    return true;
}

static bool sp_on_object_end(void *p) { return sp_on_end((sp_ctx_t *)p, true); }
static bool sp_on_array_end(void *p)  { return sp_on_end((sp_ctx_t *)p, false); }

typedef struct {
    var_e   type;
    char   *ptr;
    uint32_t cap;
    const st_enum_t *tab;   /* 非 NULL：按枚举名字解析 */
} sp_target_t;

/* 取出当前值应写入的位置；返回 false 表示忽略（未知字段/多余元素） */
static bool sp_target(sp_ctx_t *c, sp_target_t *t)
{
    sp_frame_t *top;

    if (c->depth == 0U) {
        sp_set_err(c, ST_ERR_TYPE);         /* 顶层必须是 object */
        return false;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        return false;
    }
    if (top->kind == SP_OBJ) {
        const st_field_t *f = c->field;

        c->field = NULL;
        c->pending = false;
        if (f == NULL) {
            return false;
        }
        t->type = f->type;
        t->ptr = top->base + f->offset;
        t->cap = f->elem_size;
        t->tab = ST_ENUM_TAB(f, f->type);
        return true;
    }
    if (!c->elem_valid) {
        return false;
    }
    c->elem_valid = false;
    t->type = top->field->elem_type;
    t->ptr = c->elem;
    t->cap = (t->type == VAR_STRING) ? top->field->elem_size : 0U;
    t->tab = ST_ENUM_TAB(top->field, top->field->elem_type);
    return true;
}

/* 将整数字符串按目标字段类型写入（带宽度/符号检查） */
static int st_store_text_int(var_e type, char *dst, const char *str)
{
    bool neg;
    uint64_t mag;

    if (!strconv_parse_int64(str, &neg, &mag)) {
        return ST_ERR_TYPE;
    }
    return st_store_int(type, dst, neg, mag);
}

static bool sp_on_string(void *p, const char *str)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;
    uint32_t n;

    if (c->err != 0) {
        return false;
    }
    if (!sp_target(c, &t)) {
        return c->err == 0;                 /* 未知字段/多余元素：继续 */
    }
#if ST_ENABLE_ENUM
    /* 枚举：字符串按名字查表，写入底层整数 */
    if (t.tab != NULL && t.type != VAR_STRING) {
        int32_t v;
        int rc;

        if (!st_enum_value_find(t.tab, str, &v)) {
            /* 未知名字：先按整数文本解析（如 "2"） */
            if (st_store_text_int(t.type, t.ptr, str) == ST_OK) {
                return true;
            }
            if (c->enum_max) {
                int erc = sp_store_enum_max(t.type, t.ptr);

                if (erc != ST_OK) {
                    sp_set_err(c, erc);
                    return false;
                }
                return true;                /* 写入该宽度最大值后继续解析 */
            }
            sp_set_err(c, ST_ERR_RANGE);    /* 默认拒绝未知枚举名 */
            return false;
        }
        rc = sp_store_int(t.type, t.ptr, v);
        if (rc != ST_OK) {
            sp_set_err(c, rc);
            return false;
        }
        return true;
    }
#endif
    if (t.type != VAR_STRING) {
        /* 数值字段允许字符串形式：先整数，再浮点 */
        int rc = st_store_text_int(t.type, t.ptr, str);

        if (rc == ST_OK) {
            return true;
        }
        if (rc != ST_ERR_TYPE) {
            sp_set_err(c, rc);          /* 溢出等错误原样上报 */
            return false;
        }
        if (t.type == VAR_FLOAT32) {
            float f;

            if (strconv_to_float(str, &f)) {
                *(float *)t.ptr = f;
                return true;
            }
        } else if (t.type == VAR_FLOAT64) {
            double d;

            if (strconv_to_double(str, &d)) {
                *(double *)t.ptr = d;
                return true;
            }
        }
        sp_set_err(c, ST_ERR_TYPE);
        return false;
    }
    n = (uint32_t)strlen(str);
    if (n >= t.cap) {
        if (!c->truncate) {
            sp_set_err(c, ST_ERR_RANGE);
            return false;
        }
        n = t.cap - 1U;
    }
    memcpy(t.ptr, str, n);
    t.ptr[n] = '\0';
    return true;
}

static bool sp_on_boolean(void *p, bool value)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;

    if (c->err != 0) {
        return false;
    }
    if (!sp_target(c, &t)) {
        return c->err == 0;
    }
    if (t.type != VAR_BOOL) {
        sp_set_err(c, ST_ERR_TYPE);
        return false;
    }
    *(bool *)t.ptr = value;
    return true;
}

static bool sp_on_null(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;

    if (c->err != 0) {
        return false;
    }
    (void)sp_target(c, &t);                 /* null：消费位置但不修改 */
    return c->err == 0;
}

static int sp_store_number(var_e type, char *dst, const char *raw)
{
    if (type == VAR_FLOAT32) {
        float v;

        if (!strconv_to_float(raw, &v)) return ST_ERR_TYPE;
        *(float *)dst = v;
        return ST_OK;
    }
    if (type == VAR_FLOAT64) {
        double v;

        if (!strconv_to_double(raw, &v)) return ST_ERR_TYPE;
        *(double *)dst = v;
        return ST_OK;
    }
    {
        bool neg;
        uint64_t mag;

        if (!strconv_parse_int64(raw, &neg, &mag)) return ST_ERR_TYPE;
        return st_store_int(type, dst, neg, mag);
    }
}

static bool sp_on_number(void *p, const char *raw, double value)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;
    int rc;

    (void)value;
    if (c->err != 0) {
        return false;
    }
    if (!sp_target(c, &t)) {
        return c->err == 0;
    }
    if (t.type == VAR_BOOL || t.type == VAR_STRING ||
        t.type == VAR_OBJECT || t.type == VAR_ARRAY) {
        sp_set_err(c, ST_ERR_TYPE);
        return false;
    }
    rc = sp_store_number(t.type, t.ptr, raw);
    if (rc != ST_OK) {
        sp_set_err(c, rc);
        return false;
    }
    return true;
}

static const json_in_cb_t s_sp_cb = {
    sp_on_object, sp_on_object_end, sp_on_array, sp_on_array_end,
    sp_on_member, sp_on_item, sp_on_string, sp_on_number,
    sp_on_boolean, sp_on_null
};

static int st_parse_stream(const st_desc_t *desc, void *obj, stream_t *in,
                           uint32_t flags)
{
    sp_ctx_t c;
    json_in_t ji;
    char sbuf[ST_STR_SCRATCH];
    int st;

    memset(&c, 0, sizeof(c));
    c.root = desc;
    c.obj = obj;
    c.truncate = ((flags & ST_F_TRUNCATE_STR) != 0U);
    c.enum_max = ((flags & ST_F_ENUM_MAX) != 0U);

    if (json_in_init(&ji, in, &s_sp_cb, &c, sbuf, sizeof(sbuf)) !=
        JSON_IN_OK) {
        return ST_ERR_PARAM;
    }
    st = json_in_read(&ji, STREAM_NO_WAIT);

    if (c.err != 0) {
        return c.err;
    }
    if (!c.root_started) {
        return ST_ERR_TYPE;                 /* 空输入 / 顶层非 object */
    }
    if (st == JSON_IN_DONE) {
        return ST_OK;
    }
    if (st == JSON_IN_ERROR) {
        return (c.depth >= ST_MAX_DEPTH) ? ST_ERR_DEPTH : ST_ERR_PARSE;
    }
    return ST_ERR_PARSE;
}

int struct_json_from_stream(const st_desc_t *desc, void *obj, stream_t *in,
                            uint32_t flags)
{
    void *tmp;
    int rc;

    if (desc == NULL || obj == NULL || in == NULL) {
        return ST_ERR_PARAM;
    }
    if ((flags & ST_F_ROLLBACK) == 0U || desc->size == 0U ||
        desc->defaults_fn == NULL || desc->free_fn == NULL) {
        return st_parse_stream(desc, obj, in, flags);
    }
    /* 事务解析：先写临时对象，成功后再整体提交 */
    tmp = ros_mem_calloc(1U, desc->size);
    if (tmp == NULL) {
        return ST_ERR_PARAM;
    }
    desc->defaults_fn(tmp);
    rc = st_parse_stream(desc, tmp, in, flags);
    if (rc == ST_OK) {
        memcpy(obj, tmp, desc->size);   /* 动态字段所有权转移到目标 */
    } else {
        desc->free_fn(tmp);
    }
    ros_mem_free(tmp);
    return rc;
}

int struct_json_from_text_ex(const st_desc_t *desc, void *obj,
                             const char *text, uint32_t len, uint32_t flags)
{
    string_stream_t ss;
    void *tmp = NULL;
    void *target = obj;
    bool rollback;
    int rc;
    uint32_t i;

    if (desc == NULL || obj == NULL || text == NULL) {
        return ST_ERR_PARAM;
    }
    if (string_stream_open_read(&ss, text,
                                (len == 0U) ? (uint32_t)strlen(text) : len) != 0) {
        return ST_ERR_PARAM;
    }

    rollback = ((flags & ST_F_ROLLBACK) != 0U) && desc->size != 0U &&
               desc->defaults_fn != NULL && desc->free_fn != NULL;
    if (rollback) {
        tmp = ros_mem_calloc(1U, desc->size);
        if (tmp == NULL) {
            return ST_ERR_PARAM;
        }
        desc->defaults_fn(tmp);
        target = tmp;
    }

    rc = st_parse_stream(desc, target, (stream_t *)&ss, flags);
    if (rc == ST_OK) {
        for (i = ss.pos; i < ss.len; i++) {
            char ch = ss.buf[i];

            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                rc = ST_ERR_PARSE;
                break;
            }
        }
    }
    if (rollback) {
        if (rc == ST_OK) {
            memcpy(obj, tmp, desc->size);   /* 提交 */
        } else {
            desc->free_fn(tmp);
        }
        ros_mem_free(tmp);
    }
    return rc;
}

int struct_json_from_text(const st_desc_t *desc, void *obj,
                          const char *text, uint32_t len)
{
    return struct_json_from_text_ex(desc, obj, text, len, 0U);
}
