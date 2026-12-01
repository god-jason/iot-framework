/*
 * struct_flatten.c - 含变长字段的结构体扁平化 / 还原
 *
 * 线性编码（按描述表字段顺序，深度优先）：
 *   标量              : type_size 字节原始数据
 *   字符串            : elem_size 字节（含 '\0' 的定长数组）
 *   嵌套结构体 obj    : 递归编码子结构体
 *   定长数组 arr      : count * 元素步长；元素为结构体时逐个递归
 *   变长数组 vec      : uint16_t 个数 + count * 元素步长
 *   变长结构体数组    : uint16_t 个数 + 每个元素递归编码
 *
 * 还原为对称过程：vec / vec_obj 按长度重建 vec 存储。
 */

#include "struct_flatten.h"

#include <string.h>

/* ============================== 公共工具 ============================== */

static uint16_t fl_type_size(var_e type)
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

/* 取字段的子描述表：静态表优先，其次惰性函数（STRUCT_DEFINE 生成类型） */
static const st_desc_t *fl_child(const st_field_t *f)
{
    if (f->child != NULL) {
        return f->child;
    }
    return (f->child_fn != NULL) ? f->child_fn() : NULL;
}

/* ============================== 编码端 ============================== */

typedef struct {
    uint8_t *buf;   /* NULL 表示只计数 */
    uint32_t cap;
    uint32_t len;
    bool     err;
} fl_out_t;

static void fl_out_bytes(fl_out_t *o, const void *src, uint32_t n)
{
    if (o->err) {
        return;
    }
    if ((uint64_t)o->len + (uint64_t)n > (uint64_t)o->cap) {
        o->err = true;
        return;
    }
    if (o->buf != NULL && n > 0U) {
        memcpy(&o->buf[o->len], src, n);
    }
    o->len += n;
}

static void fl_out_u16(fl_out_t *o, uint16_t v)
{
    fl_out_bytes(o, &v, 2U);
}

static void fl_enc_object(fl_out_t *o, const st_desc_t *desc, const void *obj);

static void fl_enc_field(fl_out_t *o, const st_field_t *f, const char *base)
{
    const char *p = base + f->offset;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = fl_child(f);

        if (child == NULL) {
            o->err = true;
            return;
        }
        fl_enc_object(o, child, p);
        break;
    }
    case VAR_ARRAY:
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            const vec_t *v = (const vec_t *)p;
            uint32_t n = vec_size(v);

            if (n > 0xFFFFU) {
                o->err = true;
                return;
            }
            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = fl_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U ||
                    (n > 0U && v->elem_size != child->size)) {
                    o->err = true;
                    return;
                }
                fl_out_u16(o, (uint16_t)n);
                for (i = 0U; i < n; i++) {
                    fl_enc_object(o, child, (const char *)vec_at(v, i));
                }
            } else {
                uint16_t esz = fl_type_size(f->elem_type);

                if (esz == 0U || v->elem_size != esz) {
                    o->err = true;
                    return;
                }
                fl_out_u16(o, (uint16_t)n);
                fl_out_bytes(o, vec_data(v), n * esz);
            }
        } else {
            uint32_t n = f->count;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = fl_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U) {
                    o->err = true;
                    return;
                }
                for (i = 0U; i < n; i++) {
                    fl_enc_object(o, child, p + (uint32_t)i * child->size);
                }
            } else {
                uint16_t esz = (f->elem_type == VAR_STRING)
                                   ? f->elem_size
                                   : fl_type_size(f->elem_type);

                if (esz == 0U) {
                    o->err = true;
                    return;
                }
                fl_out_bytes(o, p, n * esz);
            }
        }
        break;
    default: {
        uint16_t esz = (f->type == VAR_STRING) ? f->elem_size
                                               : fl_type_size(f->type);

        if (esz == 0U) {
            o->err = true;
            return;
        }
        fl_out_bytes(o, p, esz);
        break;
    }
    }
}

static void fl_enc_object(fl_out_t *o, const st_desc_t *desc, const void *obj)
{
    uint16_t i;

    for (i = 0U; i < desc->count && !o->err; i++) {
        fl_enc_field(o, &desc->fields[i], (const char *)obj);
    }
}

int struct_flatten_size(const st_desc_t *desc, const void *obj, uint32_t *size)
{
    fl_out_t o;

    if (desc == NULL || obj == NULL || size == NULL) {
        return ST_ERR_PARAM;
    }
    o.buf = NULL;
    o.cap = 0xFFFFFFFFU;
    o.len = 0U;
    o.err = false;

    fl_enc_object(&o, desc, obj);
    if (o.err) {
        return ST_ERR_PARAM;
    }
    *size = o.len;
    return ST_OK;
}

int struct_flatten(const st_desc_t *desc, const void *obj,
                   void *buf, uint32_t cap)
{
    fl_out_t o;

    if (desc == NULL || obj == NULL || buf == NULL) {
        return ST_ERR_PARAM;
    }
    o.buf = (uint8_t *)buf;
    o.cap = cap;
    o.len = 0U;
    o.err = false;

    fl_enc_object(&o, desc, obj);
    if (o.err) {
        return ST_ERR_RANGE;
    }
    return (int)o.len;
}

/* ============================== 还原端 ============================== */

typedef struct {
    const uint8_t *p;
    uint32_t       len;
    uint32_t       off;
    bool           err;
} fl_in_t;

static void fl_in_bytes(fl_in_t *in, void *dst, uint32_t n)
{
    if (in->err) {
        return;
    }
    if ((uint64_t)in->off + (uint64_t)n > (uint64_t)in->len) {
        in->err = true;
        return;
    }
    if (n > 0U) {
        memcpy(dst, &in->p[in->off], n);
    }
    in->off += n;
}

static uint16_t fl_in_u16(fl_in_t *in)
{
    uint16_t v = 0U;

    fl_in_bytes(in, &v, 2U);
    return v;
}

static void fl_dec_object(fl_in_t *in, const st_desc_t *desc, void *obj);

static void fl_dec_field(fl_in_t *in, const st_field_t *f, char *base)
{
    char *p = base + f->offset;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = fl_child(f);

        if (child == NULL) {
            in->err = true;
            return;
        }
        fl_dec_object(in, child, p);
        break;
    }
    case VAR_ARRAY:
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            vec_t *v = (vec_t *)p;
            uint16_t n = fl_in_u16(in);

            if (in->err) {
                return;
            }
            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = fl_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U) {
                    in->err = true;
                    return;
                }
                vec_deinit(v);
                if (vec_init(v, child->size, 0U) != 0) {
                    in->err = true;
                    return;
                }
                for (i = 0U; i < n; i++) {
                    uint32_t idx = vec_size(v);

                    if (vec_resize(v, idx + 1U) != 0) {
                        in->err = true;
                        return;
                    }
                    fl_dec_object(in, child, (char *)vec_at(v, idx));
                    if (in->err) {
                        return;
                    }
                }
            } else {
                uint16_t esz = fl_type_size(f->elem_type);

                if (esz == 0U) {
                    in->err = true;
                    return;
                }
                vec_deinit(v);
                if (vec_init(v, esz, 0U) != 0) {
                    in->err = true;
                    return;
                }
                if (n > 0U) {
                    if (vec_resize(v, n) != 0) {
                        in->err = true;
                        return;
                    }
                    fl_in_bytes(in, vec_data(v), (uint32_t)n * esz);
                }
            }
        } else {
            uint32_t n = f->count;

            if (f->elem_type == VAR_OBJECT) {
                const st_desc_t *child = fl_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U) {
                    in->err = true;
                    return;
                }
                for (i = 0U; i < n; i++) {
                    fl_dec_object(in, child, p + (uint32_t)i * child->size);
                    if (in->err) {
                        return;
                    }
                }
            } else {
                uint16_t esz = (f->elem_type == VAR_STRING)
                                   ? f->elem_size
                                   : fl_type_size(f->elem_type);

                if (esz == 0U) {
                    in->err = true;
                    return;
                }
                fl_in_bytes(in, p, n * esz);
            }
        }
        break;
    default: {
        uint16_t esz = (f->type == VAR_STRING) ? f->elem_size
                                               : fl_type_size(f->type);

        if (esz == 0U) {
            in->err = true;
            return;
        }
        fl_in_bytes(in, p, esz);
        break;
    }
    }
}

static void fl_dec_object(fl_in_t *in, const st_desc_t *desc, void *obj)
{
    uint16_t i;

    for (i = 0U; i < desc->count && !in->err; i++) {
        fl_dec_field(in, &desc->fields[i], (char *)obj);
    }
}

int struct_unflatten(const st_desc_t *desc, void *obj,
                     const void *buf, uint32_t len)
{
    fl_in_t in;

    if (desc == NULL || obj == NULL || buf == NULL) {
        return ST_ERR_PARAM;
    }
    in.p = (const uint8_t *)buf;
    in.len = len;
    in.off = 0U;
    in.err = false;

    fl_dec_object(&in, desc, obj);
    if (in.err || in.off != in.len) {
        return ST_ERR_PARSE;
    }
    return (int)in.off;
}
