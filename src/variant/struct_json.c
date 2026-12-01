/*
 * struct_json.c - 结构体 <-> JSON 直接互转（基于 src/json）
 *
 * 序列化：按描述表递归调用 json_out_*，直接写紧凑 JSON；
 * 反序列化：json_in 流式回调，按描述表把值写入结构体。
 * 不构造中间 JSON 树；含 vec 字段时按其长度扩容。
 */

#include "struct.h"
#include "json_in.h"
#include "json_out.h"

#include "ros_mem.h"
#include "string_stream.h"
#include "strings.h"

#include <stdlib.h>
#include <string.h>

#ifndef ST_MAX_DEPTH
#define ST_MAX_DEPTH 16U
#endif

/* json_in 字符串/键解码缓冲 */
#ifndef ST_STR_SCRATCH
#define ST_STR_SCRATCH 256U
#endif

/* ============================== 公共工具 ============================== */

static const st_desc_t *st_child(const st_field_t *f)
{
    if (f->child != NULL) {
        return f->child;
    }
    return (f->child_fn != NULL) ? f->child_fn() : NULL;
}

static uint16_t st_type_size(var_e type)
{
    switch (type) {
    case VAR_BOOL:
    case VAR_INT8:
    case VAR_UINT8:   return 1U;
    case VAR_INT16:
    case VAR_UINT16:  return 2U;
    case VAR_INT32:
    case VAR_UINT32:
    case VAR_FLOAT32: return 4U;
    case VAR_INT64:
    case VAR_UINT64:
    case VAR_FLOAT64: return 8U;
    default:          return 0U;
    }
}

/* ============================== 序列化 ============================== */

static int st_write_object(json_out_t *o, const st_desc_t *desc,
                           const void *obj);

static int st_write_scalar(json_out_t *o, var_e type, const char *base,
                           uint16_t cap)
{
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

static int st_write_field(json_out_t *o, const st_field_t *f,
                          const void *obj)
{
    const char *base = (const char *)obj + f->offset;
    int rc;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = st_child(f);

        if (child == NULL) {
            return ST_ERR_PARAM;
        }
        return st_write_object(o, child, base);
    }

    case VAR_ARRAY: {
        if (json_out_array_begin(o) != JSON_OUT_OK) {
            return ST_ERR_IO;
        }
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            const vec_t *v = (const vec_t *)base;
            uint32_t n = vec_size(v);
            uint32_t i;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = st_child(f);

                if (child == NULL ||
                    (n > 0U && v->elem_size != child->size)) {
                    return ST_ERR_PARAM;
                }
                for (i = 0U; i < n; i++) {
                    rc = st_write_object(o, child,
                                         (const char *)vec_at(v, i));
                    if (rc != ST_OK) {
                        return rc;
                    }
                }
            } else {
                uint16_t esz = st_type_size(f->elem_type);
                uint16_t cap = (f->elem_type == VAR_STRING)
                                   ? (uint16_t)v->elem_size : 0U;

                if (esz == 0U && f->elem_type != VAR_STRING) {
                    return ST_ERR_PARAM;
                }
                if (esz != 0U && n > 0U && v->elem_size != esz) {
                    return ST_ERR_PARAM;
                }
                for (i = 0U; i < n; i++) {
                    rc = st_write_scalar(o, f->elem_type,
                                         (const char *)vec_at(v, i), cap);
                    if (rc != ST_OK) {
                        return rc;
                    }
                }
            }
        } else {
            uint32_t n = f->count;
            uint32_t i;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = st_child(f);

                if (child == NULL || child->size == 0U) {
                    return ST_ERR_PARAM;
                }
                for (i = 0U; i < n; i++) {
                    rc = st_write_object(o, child,
                                         base + (uint32_t)i * child->size);
                    if (rc != ST_OK) {
                        return rc;
                    }
                }
            } else {
                uint16_t esz = (f->elem_type == VAR_STRING)
                                   ? f->elem_size
                                   : st_type_size(f->elem_type);

                if (esz == 0U) {
                    return ST_ERR_PARAM;
                }
                for (i = 0U; i < n; i++) {
                    rc = st_write_scalar(o, f->elem_type,
                                         base + (uint32_t)i * esz, esz);
                    if (rc != ST_OK) {
                        return rc;
                    }
                }
            }
        }
        return json_out_array_end(o) == JSON_OUT_OK ? ST_OK : ST_ERR_IO;
    }

    default:
        return st_write_scalar(o, f->type, base, f->elem_size);
    }
}

static int st_write_object(json_out_t *o, const st_desc_t *desc,
                           const void *obj)
{
    uint16_t i;

    if (desc == NULL || obj == NULL ||
        json_out_object_begin(o) != JSON_OUT_OK) {
        return ST_ERR_PARAM;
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
    if (json_out_init(&o, out, NULL, 0U) != JSON_OUT_OK) {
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
    if (json_out_init(&o, (stream_t *)&ss, NULL, 0U) != JSON_OUT_OK) {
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
    if (json_out_init(&o, &io, NULL, 0U) != JSON_OUT_OK) {
        return NULL;
    }
    rc = st_write_object(&o, desc, obj);
    if (rc != ST_OK || json_out_deinit(&o) != JSON_OUT_OK) {
        return NULL;
    }

    /* 第二遍：按精确容量写入 */
    text = (char *)ros_mem_malloc(need + 1U);
    if (text == NULL) {
        return NULL;
    }
    if (string_stream_open_write(&ss, text, need + 1U) != 0 ||
        json_out_init(&o, (stream_t *)&ss, NULL, 0U) != JSON_OUT_OK ||
        st_write_object(&o, desc, obj) != ST_OK ||
        json_out_deinit(&o) != JSON_OUT_OK) {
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

static void sp_on_object(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0) {
        return;
    }
    if (c->depth == 0U) {
        if (c->root_started) {
            sp_set_err(c, ST_ERR_TYPE);
            return;
        }
        c->root_started = true;
        sp_push(c, SP_OBJ, c->root, NULL, (char *)c->obj);
        return;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return;
    }
    if (top->kind == SP_OBJ) {
        const st_field_t *f = c->field;
        const st_desc_t *child;

        c->field = NULL;
        c->pending = false;
        if (f == NULL) {
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return;
        }
        if (f->type != VAR_OBJECT) {
            sp_set_err(c, ST_ERR_TYPE);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return;
        }
        child = st_child(f);
        if (child == NULL) {
            sp_set_err(c, ST_ERR_PARAM);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return;
        }
        sp_push(c, SP_OBJ, child, NULL, top->base + f->offset);
        return;
    }
    /* 数组元素 */
    if (!c->elem_valid) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return;
    }
    c->elem_valid = false;
    if (c->elem_desc == NULL) {
        sp_set_err(c, ST_ERR_TYPE);
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return;
    }
    sp_push(c, SP_OBJ, c->elem_desc, NULL, c->elem);
}

static void sp_on_array(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0) {
        return;
    }
    if (c->depth == 0U) {
        sp_set_err(c, ST_ERR_TYPE);         /* 顶层必须是 object */
        return;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        sp_push(c, SP_IGNORE, NULL, NULL, NULL);
        return;
    }
    if (top->kind == SP_OBJ) {
        const st_field_t *f = c->field;

        c->field = NULL;
        c->pending = false;
        if (f == NULL) {
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return;
        }
        if (f->type != VAR_ARRAY) {
            sp_set_err(c, ST_ERR_TYPE);
            sp_push(c, SP_IGNORE, NULL, NULL, NULL);
            return;
        }
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            vec_t *v = (vec_t *)(top->base + f->offset);
            uint16_t esz;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = st_child(f);

                esz = (child != NULL) ? child->size : 0U;
            } else {
                esz = st_type_size(f->elem_type);
            }
            if (esz == 0U) {
                sp_set_err(c, ST_ERR_PARAM);
                sp_push(c, SP_IGNORE, NULL, NULL, NULL);
                return;
            }
            vec_deinit(v);
            if (vec_init(v, esz, 0U) != 0) {
                sp_set_err(c, ST_ERR_PARAM);
                sp_push(c, SP_IGNORE, NULL, NULL, NULL);
                return;
            }
            sp_push(c, SP_ARR, NULL, f, (char *)v);
            return;
        }
        sp_push(c, SP_ARR, NULL, f, top->base + f->offset);
        return;
    }
    sp_set_err(c, ST_ERR_TYPE);             /* 不支持数组元素再是数组 */
}

static void sp_on_member(void *p, const char *key)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;

    if (c->err != 0 || c->depth == 0U) {
        return;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind != SP_OBJ) {
        return;                             /* 忽略容器内的键 */
    }
    c->field = sp_find(top->desc, key);
    c->pending = true;
}

static void sp_on_item(void *p, uint32_t index)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_frame_t *top;
    const st_field_t *f;

    if (c->err != 0 || c->depth == 0U) {
        return;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind != SP_ARR) {
        return;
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
            return;
        }
        c->elem = (char *)vec_at(v, index);
        c->elem_valid = (c->elem != NULL);
        if (f->elem_type == VAR_OBJECT) {
            c->elem_desc = st_child(f);
            if (c->elem_desc == NULL) {
                sp_set_err(c, ST_ERR_PARAM);
                c->elem_valid = false;
            }
        }
        return;
    }

    if (index >= f->count) {
        sp_set_err(c, ST_ERR_RANGE);
        return;
    }
    if (f->elem_type == VAR_OBJECT) {
        const st_desc_t *child = st_child(f);

        if (child == NULL || child->size == 0U) {
            sp_set_err(c, ST_ERR_PARAM);
            return;
        }
        c->elem = top->base + (uint32_t)index * child->size;
        c->elem_desc = child;
        c->elem_valid = true;
        return;
    }
    {
        uint16_t stride = (f->elem_type == VAR_STRING)
                              ? f->elem_size
                              : st_type_size(f->elem_type);

        if (stride == 0U) {
            sp_set_err(c, ST_ERR_PARAM);
            return;
        }
        c->elem = top->base + (uint32_t)index * stride;
        c->elem_valid = true;
    }
}

static void sp_on_end(sp_ctx_t *c, bool object)
{
    sp_frame_t *top;

    if (c->err != 0) {
        return;
    }
    if (c->depth == 0U) {
        sp_set_err(c, ST_ERR_PARSE);
        return;
    }
    top = &c->stack[c->depth - 1U];
    if (top->kind == SP_IGNORE) {
        c->depth--;
        return;
    }
    if ((object && top->kind != SP_OBJ) ||
        (!object && top->kind != SP_ARR)) {
        sp_set_err(c, ST_ERR_PARSE);
        return;
    }
    c->elem_valid = false;
    c->depth--;
}

static void sp_on_object_end(void *p) { sp_on_end((sp_ctx_t *)p, true); }
static void sp_on_array_end(void *p)  { sp_on_end((sp_ctx_t *)p, false); }

typedef struct {
    var_e   type;
    char   *ptr;
    uint16_t cap;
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
        return true;
    }
    if (!c->elem_valid) {
        return false;
    }
    c->elem_valid = false;
    t->type = top->field->elem_type;
    t->ptr = c->elem;
    t->cap = (t->type == VAR_STRING) ? top->field->elem_size : 0U;
    return true;
}

static void sp_on_string(void *p, const char *str)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;
    uint32_t n;

    if (c->err != 0 || !sp_target(c, &t)) {
        return;
    }
    if (t.type != VAR_STRING) {
        sp_set_err(c, ST_ERR_TYPE);
        return;
    }
    n = (uint32_t)strlen(str);
    if (n >= t.cap) {
        if (!c->truncate) {
            sp_set_err(c, ST_ERR_RANGE);
            return;
        }
        n = t.cap - 1U;
    }
    memcpy(t.ptr, str, n);
    t.ptr[n] = '\0';
}

static void sp_on_boolean(void *p, bool value)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;

    if (c->err != 0 || !sp_target(c, &t)) {
        return;
    }
    if (t.type != VAR_BOOL) {
        sp_set_err(c, ST_ERR_TYPE);
        return;
    }
    *(bool *)t.ptr = value;
}

static void sp_on_null(void *p)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;

    if (c->err != 0) {
        return;
    }
    (void)sp_target(c, &t);                 /* null：消费位置但不修改 */
}

static int sp_store_number(var_e type, char *dst, const char *raw)
{
    switch (type) {
    case VAR_INT8: {
        int32_t v;
        if (!str_parse_int(raw, &v)) return ST_ERR_TYPE;
        if (v < INT8_MIN || v > INT8_MAX) return ST_ERR_RANGE;
        *(int8_t *)dst = (int8_t)v;
        break;
    }
    case VAR_UINT8: {
        uint32_t v;
        if (!str_parse_uint(raw, &v)) return ST_ERR_TYPE;
        if (v > UINT8_MAX) return ST_ERR_RANGE;
        *(uint8_t *)dst = (uint8_t)v;
        break;
    }
    case VAR_INT16: {
        int32_t v;
        if (!str_parse_int(raw, &v)) return ST_ERR_TYPE;
        if (v < INT16_MIN || v > INT16_MAX) return ST_ERR_RANGE;
        *(int16_t *)dst = (int16_t)v;
        break;
    }
    case VAR_UINT16: {
        uint32_t v;
        if (!str_parse_uint(raw, &v)) return ST_ERR_TYPE;
        if (v > UINT16_MAX) return ST_ERR_RANGE;
        *(uint16_t *)dst = (uint16_t)v;
        break;
    }
    case VAR_INT32: {
        int32_t v;
        if (!str_parse_int(raw, &v)) return ST_ERR_TYPE;
        *(int32_t *)dst = v;
        break;
    }
    case VAR_UINT32: {
        uint32_t v;
        if (!str_parse_uint(raw, &v)) return ST_ERR_TYPE;
        *(uint32_t *)dst = v;
        break;
    }
    case VAR_INT64: {
        char *ep = NULL;
        long long v = strtoll(raw, &ep, 10);

        if (ep == raw || *ep != '\0') return ST_ERR_TYPE;
        *(int64_t *)dst = (int64_t)v;
        break;
    }
    case VAR_UINT64: {
        char *ep = NULL;
        unsigned long long v = strtoull(raw, &ep, 10);

        if (ep == raw || *ep != '\0' || raw[0] == '-') {
            return ST_ERR_TYPE;
        }
        *(uint64_t *)dst = (uint64_t)v;
        break;
    }
    case VAR_FLOAT32: {
        float v;
        if (!str_parse_float(raw, &v)) return ST_ERR_TYPE;
        *(float *)dst = v;
        break;
    }
    case VAR_FLOAT64: {
        char *ep = NULL;
        double v = strtod(raw, &ep);

        if (ep == raw || *ep != '\0') return ST_ERR_TYPE;
        *(double *)dst = v;
        break;
    }
    default:
        return ST_ERR_TYPE;
    }
    return ST_OK;
}

static void sp_on_number(void *p, const char *raw, double value)
{
    sp_ctx_t *c = (sp_ctx_t *)p;
    sp_target_t t;
    int rc;

    (void)value;
    if (c->err != 0 || !sp_target(c, &t)) {
        return;
    }
    if (t.type == VAR_BOOL || t.type == VAR_STRING ||
        t.type == VAR_OBJECT || t.type == VAR_ARRAY) {
        sp_set_err(c, ST_ERR_TYPE);
        return;
    }
    rc = sp_store_number(t.type, t.ptr, raw);
    if (rc != ST_OK) {
        sp_set_err(c, rc);
    }
}

static const json_in_cb_t s_sp_cb = {
    sp_on_object, sp_on_object_end, sp_on_array, sp_on_array_end,
    sp_on_member, sp_on_item, sp_on_string, sp_on_number,
    sp_on_boolean, sp_on_null
};

int struct_json_from_text_ex(const st_desc_t *desc, void *obj,
                             const char *text, uint32_t len, uint32_t flags)
{
    sp_ctx_t c;
    string_stream_t ss;
    json_in_t ji;
    char sbuf[ST_STR_SCRATCH];
    int st;

    if (desc == NULL || obj == NULL || text == NULL) {
        return ST_ERR_PARAM;
    }
    if (string_stream_open_read(&ss, text,
                                (len == 0U) ? (uint32_t)strlen(text) : len) != 0) {
        return ST_ERR_PARAM;
    }

    memset(&c, 0, sizeof(c));
    c.root = desc;
    c.obj = obj;
    c.truncate = ((flags & ST_F_TRUNCATE_STR) != 0U);

    if (json_in_init(&ji, (stream_t *)&ss, &s_sp_cb, &c, sbuf, sizeof(sbuf)) !=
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
        uint32_t i;

        for (i = ss.pos; i < ss.len; i++) {
            char ch = ss.buf[i];

            if (ch != ' ' && ch != '\t' && ch != '\r' && ch != '\n') {
                return ST_ERR_PARSE;
            }
        }
        return ST_OK;
    }
    if (st == JSON_IN_ERROR) {
        return (c.depth >= ST_MAX_DEPTH) ? ST_ERR_DEPTH : ST_ERR_PARSE;
    }
    return ST_ERR_PARSE;
}

int struct_json_from_text(const st_desc_t *desc, void *obj,
                          const char *text, uint32_t len)
{
    return struct_json_from_text_ex(desc, obj, text, len, 0U);
}
