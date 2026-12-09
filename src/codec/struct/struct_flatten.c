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

/*
 * 编码写出：buf 为 NULL 时只累计长度（容量探测阶段），否则拷贝。
 * 以 64 位判断 len+n 是否越界，避免 32 位加法回绕绕过检查；
 * 一旦溢出即置 err，后续写入全部短路。
 */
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

/* 写出 uint16 计数；格式为本机字节序，与解码端对称。 */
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

/*
 * 单个字段编码后的最小字节数（表驱动，递归结构体字段）。
 * 返回 0 表示描述非法；用于校验不可信 vec 长度，防止按伪造计数先做大分配。
 */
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

/*
 * 整张描述表的最小字节数：逐字段求和并在每步做 uint32 上界检查。
 * 与 fl_enc_object 的遍历顺序一致，供解码端做长度合理性预检。
 */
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

/*
 * 按字段类型编码单个字段（线性、深度优先）：
 *   - 标量/字符串：直接拷贝 elem_size / type_size 字节；
 *   - 对象：递归子描述表；
 *   - arr（定长）：按 count×步长顺序写，结构体元素逐个递归；
 *   - vec：先写 uint16 个数，再写内容；写入前校验 elem_size 与描述一致。
 * 任何描述不一致（child 为空、vec 元素尺寸不符、字段长度非法）都置 err，
 * 因为扁平化格式没有版本头，静默写出会导致后续无法还原。
 */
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

                if (esz == 0U || (n > 0U && v->elem_size != esz)) {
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

/*
 * 递归编码一个结构体：按描述表字段顺序调用 fl_enc_field。
 * 深度超过 ST_MAX_DEPTH 直接置错，避免描述表成环或恶意嵌套导致栈溢出。
 */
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

/*
 * 计算扁平化所需字节数（不写缓冲）。错误（描述非法/超深）返回 ST_ERR_PARAM。
 * 这里 cap 取 UINT32_MAX，仅做长度累加；真正的容量校验交给 struct_flatten。
 */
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

/*
 * 把结构体编码到调用方缓冲，成功返回实际写入字节数（int），
 * 容量不足或描述非法返回 ST_ERR_RANGE。
 * 注意：失败时缓冲区可能已被部分写入，调用方不应使用其内容。
 */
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

/*
 * 解码读取：从输入游标拷贝 n 字节，越界（64 位判定）即置 err。
 * 与编码端对称；失败后所有后续读取短路，obj 可能只被部分写入。
 */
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

/* 读取 uint16 计数；越界时返回 0 并置 err，由调用方检查 in->err。 */
static uint16_t fl_in_u16(fl_in_t *in)
{
    uint16_t v = 0U;

    fl_in_bytes(in, &v, 2U);
    return v;
}

static void fl_dec_object(fl_in_t *in, const st_desc_t *desc, void *obj,
                          uint32_t depth);

/*
 * 解码单个字段，是编码端的镜像：
 *   - 标量/字符串：读取后对字符串字段强制末字节为 '\0'，防御损坏/恶意数据
 *     导致后续字符串操作越界；
 *   - 对象：递归；
 *   - arr：定长数组按 count 逐个解，结构体元素递归，字符串元素逐个补 '\0'；
 *   - vec：先读 uint16 个数，用 fl_min_desc_size 预检“声明长度 × 最小元素尺寸”
 *     是否不超过剩余字节，再 vec_deinit/vec_init 重建，避免按伪造计数大分配。
 * 解码前会释放旧 vec 存储；失败时结构体处于“已部分写入 + err”状态，
 * 调用方不应假定字段仍是原值。
 */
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

/*
 * 递归解码一个结构体，深度超限即置错。
 * 与 fl_enc_object 严格同序，保证同一固件版本内编解码对称。
 */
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

/*
 * 从扁平缓冲还原结构体，成功返回消耗字节数（int）。
 * 要求严格消费完整缓冲（in.off == len），多余字节视为 ST_ERR_PARSE，
 * 以便发现版本/布局不匹配；解出 vec 失败时可能已部分修改 obj。
 * 注意：该格式无 magic/version/CRC，跨版本/跨平台应改用 JSON 或加外层头。
 */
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
