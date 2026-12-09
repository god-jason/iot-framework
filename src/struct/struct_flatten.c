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
 *
 * 注意：该格式为本机字节序、按结构体布局编码，不含 magic/version/CRC，
 * 仅适用于同一固件版本内部持久化；跨版本/跨平台请使用 JSON 或增加外层头。
 * 解码会校验 vec 长度与剩余字节数，并对字符串字段强制 '\0' 结尾。
 */

#include "struct_flatten.h"
#include "struct_internal.h"

#include <string.h>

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

static void fl_enc_object(fl_out_t *o, const st_desc_t *desc, const void *obj,
                          uint32_t depth);

/*
 * 描述表编码后的最小字节数（用于校验不可信 vec 长度，防止先大分配）。
 * 返回 0 表示描述非法或嵌套过深。
 */
static uint32_t fl_min_desc_size(const st_desc_t *desc, uint32_t depth);

static uint32_t fl_min_field_size(const st_field_t *f, uint32_t depth)
{
    uint64_t n;

    if (depth > ST_MAX_DEPTH) {
        return 0U;
    }
    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = st_field_child(f);

        return (child != NULL) ? fl_min_desc_size(child, depth + 1U) : 0U;
    }
    case VAR_ARRAY:
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            return 2U;                  /* uint16 个数 */
        }
        if (f->elem_type == VAR_OBJECT) {
            const st_desc_t *child = st_field_child(f);
            uint32_t elem = (child != NULL)
                                ? fl_min_desc_size(child, depth + 1U) : 0U;

            if (elem == 0U) {
                return 0U;
            }
            n = (uint64_t)f->count * elem;
        } else {
            uint32_t esz = (f->elem_type == VAR_STRING)
                               ? f->elem_size : st_type_size(f->elem_type);
            n = (uint64_t)f->count * esz;
        }
        break;
    default: {
        uint32_t esz = (f->type == VAR_STRING) ? f->elem_size
                                               : st_type_size(f->type);
        n = esz;
        break;
    }
    }
    return (n > UINT32_MAX) ? 0U : (uint32_t)n;
}

static uint32_t fl_min_desc_size(const st_desc_t *desc, uint32_t depth)
{
    uint64_t sum = 0U;
    uint32_t i;

    if (desc == NULL || depth > ST_MAX_DEPTH) {
        return 0U;
    }
    for (i = 0U; i < desc->count; i++) {
        uint32_t n = fl_min_field_size(&desc->fields[i], depth);

        if (n == 0U) {
            return 0U;
        }
        sum += n;
        if (sum > UINT32_MAX) {
            return 0U;
        }
    }
    return (uint32_t)sum;
}

static void fl_enc_field(fl_out_t *o, const st_field_t *f, const char *base,
                         uint32_t depth)
{
    const char *p = base + f->offset;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = st_field_child(f);

        if (child == NULL) {
            o->err = true;
            return;
        }
        fl_enc_object(o, child, p, depth + 1U);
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
                const st_desc_t *child = st_field_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U ||
                    (n > 0U && v->elem_size != child->size)) {
                    o->err = true;
                    return;
                }
                fl_out_u16(o, (uint16_t)n);
                for (i = 0U; i < n; i++) {
                    fl_enc_object(o, child, (const char *)vec_at(v, i),
                                  depth + 1U);
                }
            } else {
                uint32_t esz = st_type_size(f->elem_type);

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
                const st_desc_t *child = st_field_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U) {
                    o->err = true;
                    return;
                }
                for (i = 0U; i < n; i++) {
                    fl_enc_object(o, child, p + (uint32_t)i * child->size,
                                  depth + 1U);
                }
            } else {
                uint32_t esz = (f->elem_type == VAR_STRING)
                                   ? f->elem_size
                                   : st_type_size(f->elem_type);

                if (esz == 0U) {
                    o->err = true;
                    return;
                }
                fl_out_bytes(o, p, n * esz);
            }
        }
        break;
    default: {
        uint32_t esz = (f->type == VAR_STRING) ? f->elem_size
                                               : st_type_size(f->type);

        if (esz == 0U) {
            o->err = true;
            return;
        }
        fl_out_bytes(o, p, esz);
        break;
    }
    }
}

static void fl_enc_object(fl_out_t *o, const st_desc_t *desc, const void *obj,
                          uint32_t depth)
{
    uint32_t i;

    if (depth > ST_MAX_DEPTH) {
        o->err = true;
        return;
    }
    for (i = 0U; i < desc->count && !o->err; i++) {
        fl_enc_field(o, &desc->fields[i], (const char *)obj, depth);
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

    fl_enc_object(&o, desc, obj, 0U);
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

    fl_enc_object(&o, desc, obj, 0U);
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

static void fl_dec_object(fl_in_t *in, const st_desc_t *desc, void *obj,
                          uint32_t depth);

static void fl_dec_field(fl_in_t *in, const st_field_t *f, char *base,
                         uint32_t depth)
{
    char *p = base + f->offset;

    switch (f->type) {
    case VAR_OBJECT: {
        const st_desc_t *child = st_field_child(f);

        if (child == NULL) {
            in->err = true;
            return;
        }
        fl_dec_object(in, child, p, depth + 1U);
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
                const st_desc_t *child = st_field_child(f);
                uint32_t i;

                uint32_t elem_min;

                if (child == NULL || child->size == 0U) {
                    in->err = true;
                    return;
                }
                elem_min = fl_min_desc_size(child, depth + 1U);
                if (elem_min == 0U ||
                    (uint64_t)n * elem_min >
                        (uint64_t)(in->len - in->off)) {
                    in->err = true;     /* 长度与剩余数据不符，拒绝大分配 */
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
                    fl_dec_object(in, child, (char *)vec_at(v, idx),
                                  depth + 1U);
                    if (in->err) {
                        return;
                    }
                }
            } else {
                uint32_t esz = st_type_size(f->elem_type);

                if (esz == 0U) {
                    in->err = true;
                    return;
                }
                if ((uint64_t)n * esz > (uint64_t)(in->len - in->off)) {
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
                const st_desc_t *child = st_field_child(f);
                uint32_t i;

                if (child == NULL || child->size == 0U) {
                    in->err = true;
                    return;
                }
                for (i = 0U; i < n; i++) {
                    fl_dec_object(in, child, p + (uint32_t)i * child->size,
                                  depth + 1U);
                    if (in->err) {
                        return;
                    }
                }
            } else {
                uint32_t esz = (f->elem_type == VAR_STRING)
                                   ? f->elem_size
                                   : st_type_size(f->elem_type);

                if (esz == 0U) {
                    in->err = true;
                    return;
                }
                fl_in_bytes(in, p, n * esz);
                if (!in->err && f->elem_type == VAR_STRING && esz > 0U) {
                    uint32_t i;

                    for (i = 0U; i < n; i++) {
                        p[i * esz + esz - 1U] = '\0';   /* 强制字符串结尾 */
                    }
                }
            }
        }
        break;
    default: {
        uint32_t esz = (f->type == VAR_STRING) ? f->elem_size
                                               : st_type_size(f->type);

        if (esz == 0U) {
            in->err = true;
            return;
        }
        fl_in_bytes(in, p, esz);
        if (!in->err && f->type == VAR_STRING && esz > 0U) {
            p[esz - 1U] = '\0';         /* 强制字符串结尾 */
        }
        break;
    }
    }
}

static void fl_dec_object(fl_in_t *in, const st_desc_t *desc, void *obj,
                          uint32_t depth)
{
    uint32_t i;

    if (depth > ST_MAX_DEPTH) {
        in->err = true;
        return;
    }
    for (i = 0U; i < desc->count && !in->err; i++) {
        fl_dec_field(in, &desc->fields[i], (char *)obj, depth);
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

    fl_dec_object(&in, desc, obj, 0U);
    if (in.err || in.off != in.len) {
        return ST_ERR_PARSE;
    }
    return (int)in.off;
}
