/*
 * struct_json.c - 结构体 <-> JSON 直接互转
 *
 * 解析：单遍递归下降，按键名匹配字段表，直接写结构体；
 * 序列化：按字段表顺序直接写紧凑 JSON。
 * 不构造 var_t / cJSON 树；普通字段解析不分配堆内存，
 * 变长数组（vec_t）字段按需扩容。
 */

#include "struct.h"
#include "strings.h"
#include "ros_mem.h"

#include <float.h>
#include <stdlib.h>
#include <string.h>

#ifndef ST_MAX_DEPTH
#define ST_MAX_DEPTH 16U
#endif

/* ============================== 读入端 ============================== */

typedef struct {
    const char *p;
    const char *end;
    uint16_t    depth;
    bool        truncate;   /* 字符串超长时截断 */
} st_reader_t;

static bool st_is_space(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static void st_skip_ws(st_reader_t *r)
{
    while (r->p < r->end && st_is_space(*r->p)) {
        r->p++;
    }
}

static bool st_match_lit(st_reader_t *r, const char *lit, uint32_t n)
{
    if ((uint32_t)(r->end - r->p) < n || memcmp(r->p, lit, n) != 0) {
        return false;
    }
    r->p += n;
    return true;
}

static int st_hex4(const char *p, uint32_t *out)
{
    uint32_t v = 0U;
    int i;

    for (i = 0; i < 4; i++) {
        char c = p[i];
        uint32_t d;

        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a') + 10U;
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A') + 10U;
        } else {
            return -1;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

/* 编码为 UTF-8，返回字节数（1..4） */
static uint32_t st_utf8_put(uint32_t cp, char out[4])
{
    if (cp <= 0x7FU) {
        out[0] = (char)cp;
        return 1U;
    }
    if (cp <= 0x7FFU) {
        out[0] = (char)(0xC0U | (cp >> 6));
        out[1] = (char)(0x80U | (cp & 0x3FU));
        return 2U;
    }
    if (cp <= 0xFFFFU) {
        out[0] = (char)(0xE0U | (cp >> 12));
        out[1] = (char)(0x80U | ((cp >> 6) & 0x3FU));
        out[2] = (char)(0x80U | (cp & 0x3FU));
        return 3U;
    }
    out[0] = (char)(0xF0U | (cp >> 18));
    out[1] = (char)(0x80U | ((cp >> 12) & 0x3FU));
    out[2] = (char)(0x80U | ((cp >> 6) & 0x3FU));
    out[3] = (char)(0x80U | (cp & 0x3FU));
    return 4U;
}

/*
 * 解析一个 JSON 字符串。
 * out 为 NULL 时只跳过；否则按 UTF-8 写入，cap 含结尾 '\0'。
 * 超长时仍会消费完整个字符串，返回 ST_ERR_RANGE。
 */
static int st_parse_string(st_reader_t *r, char *out, uint32_t cap, bool trunc)
{
    uint32_t n = 0U;
    bool overflow = false;

    if (r->p >= r->end || *r->p != '"') {
        return ST_ERR_PARSE;
    }
    r->p++;

    while (r->p < r->end) {
        char c = *r->p++;

        if (c == '"') {
            if (out != NULL) {
                if (!overflow && n < cap) {
                    out[n] = '\0';
                } else if (cap > 0U) {
                    out[cap - 1U] = '\0';
                    overflow = true;
                }
            }
            if (overflow && !trunc) {
                return ST_ERR_RANGE;
            }
            return ST_OK;
        }
        if ((unsigned char)c < 0x20U) {
            return ST_ERR_PARSE;
        }
        if (c != '\\') {
            if (out != NULL && !overflow) {
                if (n + 1U < cap) {
                    out[n++] = c;
                } else {
                    overflow = true;
                }
            }
            continue;
        }

        /* 转义 */
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        c = *r->p++;
        if (c == 'u') {
            uint32_t cp;
            char utf8[4];
            uint32_t k;
            uint32_t len;

            if ((uint32_t)(r->end - r->p) < 4U || st_hex4(r->p, &cp) != 0) {
                return ST_ERR_PARSE;
            }
            r->p += 4;
            /* 高代理 + 低代理 */
            if (cp >= 0xD800U && cp <= 0xDBFFU &&
                (uint32_t)(r->end - r->p) >= 6U &&
                r->p[0] == '\\' && r->p[1] == 'u') {
                uint32_t lo;

                if (st_hex4(r->p + 2, &lo) == 0 &&
                    lo >= 0xDC00U && lo <= 0xDFFFU) {
                    cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
                    r->p += 6;
                }
            }
            len = st_utf8_put(cp, utf8);
            for (k = 0U; k < len; k++) {
                if (out != NULL && !overflow) {
                    if (n + 1U < cap) {
                        out[n++] = utf8[k];
                    } else {
                        overflow = true;
                    }
                }
            }
            continue;
        }

        switch (c) {
        case '"':  c = '"';  break;
        case '\\': c = '\\'; break;
        case '/':  c = '/';  break;
        case 'b':  c = '\b'; break;
        case 'f':  c = '\f'; break;
        case 'n':  c = '\n'; break;
        case 'r':  c = '\r'; break;
        case 't':  c = '\t'; break;
        default:
            return ST_ERR_PARSE;
        }
        if (out != NULL && !overflow) {
            if (n + 1U < cap) {
                out[n++] = c;
            } else {
                overflow = true;
            }
        }
    }
    return ST_ERR_PARSE;
}

/* 跳过任意 JSON 值 */
static int st_skip_value(st_reader_t *r);

static int st_skip_container(st_reader_t *r, char open)
{
    char close = (open == '{') ? '}' : ']';

    if (r->depth >= ST_MAX_DEPTH) {
        return ST_ERR_DEPTH;
    }
    r->depth++;
    st_skip_ws(r);
    if (r->p < r->end && *r->p == close) {
        r->p++;
        r->depth--;
        return ST_OK;
    }
    for (;;) {
        int rc;

        if (open == '{') {
            if (st_parse_string(r, NULL, 0U, false) != ST_OK) {
                return ST_ERR_PARSE;
            }
            st_skip_ws(r);
            if (r->p >= r->end || *r->p != ':') {
                return ST_ERR_PARSE;
            }
            r->p++;
        }
        rc = st_skip_value(r);
        if (rc != ST_OK) {
            return rc;
        }
        st_skip_ws(r);
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        if (*r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (*r->p == close) {
            r->p++;
            r->depth--;
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }
}

static int st_skip_value(st_reader_t *r)
{
    const char *start;

    st_skip_ws(r);
    if (r->p >= r->end) {
        return ST_ERR_PARSE;
    }
    if (*r->p == '"') {
        return st_parse_string(r, NULL, 0U, false);
    }
    if (*r->p == '{' || *r->p == '[') {
        return st_skip_container(r, *r->p++);
    }
    if (*r->p == 't' || *r->p == 'f' || *r->p == 'n') {
        if (st_match_lit(r, "true", 4U) || st_match_lit(r, "false", 5U) ||
            st_match_lit(r, "null", 4U)) {
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }
    /* 数字：读到分隔符 */
    start = r->p;
    while (r->p < r->end && *r->p != ',' && *r->p != '}' && *r->p != ']' &&
           !st_is_space(*r->p)) {
        r->p++;
    }
    return (r->p > start) ? ST_OK : ST_ERR_PARSE;
}

/* 读取数字 token（不校验合法性） */
static int st_read_number(st_reader_t *r, char *buf, uint32_t cap)
{
    uint32_t n = 0U;

    st_skip_ws(r);
    while (r->p < r->end && *r->p != ',' && *r->p != '}' && *r->p != ']' &&
           !st_is_space(*r->p)) {
        if (n + 1U >= cap) {
            return ST_ERR_RANGE;
        }
        buf[n++] = *r->p++;
    }
    if (n == 0U) {
        return ST_ERR_PARSE;
    }
    buf[n] = '\0';
    return ST_OK;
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
    default:         return 0U;
    }
}

static int st_parse_scalar(var_e type, void *dst, uint16_t cap,
                           st_reader_t *r)
{
    char tok[48];
    int rc;

    st_skip_ws(r);

    /* null：不修改字段 */
    if (r->p < r->end && *r->p == 'n') {
        if (st_match_lit(r, "null", 4U)) {
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }

    if (type == VAR_BOOL) {
        if (st_match_lit(r, "true", 4U)) {
            *(bool *)dst = true;
            return ST_OK;
        }
        if (st_match_lit(r, "false", 5U)) {
            *(bool *)dst = false;
            return ST_OK;
        }
        return ST_ERR_TYPE;
    }
    if (type == VAR_STRING) {
        return st_parse_string(r, (char *)dst, cap, r->truncate);
    }

    rc = st_read_number(r, tok, sizeof(tok));
    if (rc != ST_OK) {
        return rc;
    }

    switch (type) {
    case VAR_INT8: {
        int32_t v;
        if (!str_parse_int(tok, &v)) return ST_ERR_TYPE;
        if (v < INT8_MIN || v > INT8_MAX) return ST_ERR_RANGE;
        *(int8_t *)dst = (int8_t)v;
        break;
    }
    case VAR_UINT8: {
        uint32_t v;
        if (!str_parse_uint(tok, &v)) return ST_ERR_TYPE;
        if (v > UINT8_MAX) return ST_ERR_RANGE;
        *(uint8_t *)dst = (uint8_t)v;
        break;
    }
    case VAR_INT16: {
        int32_t v;
        if (!str_parse_int(tok, &v)) return ST_ERR_TYPE;
        if (v < INT16_MIN || v > INT16_MAX) return ST_ERR_RANGE;
        *(int16_t *)dst = (int16_t)v;
        break;
    }
    case VAR_UINT16: {
        uint32_t v;
        if (!str_parse_uint(tok, &v)) return ST_ERR_TYPE;
        if (v > UINT16_MAX) return ST_ERR_RANGE;
        *(uint16_t *)dst = (uint16_t)v;
        break;
    }
    case VAR_INT32: {
        int32_t v;
        if (!str_parse_int(tok, &v)) return ST_ERR_TYPE;
        *(int32_t *)dst = v;
        break;
    }
    case VAR_UINT32: {
        uint32_t v;
        if (!str_parse_uint(tok, &v)) return ST_ERR_TYPE;
        *(uint32_t *)dst = v;
        break;
    }
    case VAR_INT64: {
        char *ep = NULL;
        long long v = strtoll(tok, &ep, 10);
        if (ep == tok || *ep != '\0') return ST_ERR_TYPE;
        *(int64_t *)dst = (int64_t)v;
        break;
    }
    case VAR_UINT64: {
        char *ep = NULL;
        unsigned long long v = strtoull(tok, &ep, 10);
        if (ep == tok || *ep != '\0' || (tok[0] == '-')) return ST_ERR_TYPE;
        *(uint64_t *)dst = (uint64_t)v;
        break;
    }
    case VAR_FLOAT32: {
        float v;
        if (!str_parse_float(tok, &v)) return ST_ERR_TYPE;
        *(float *)dst = v;
        break;
    }
    case VAR_FLOAT64: {
        char *ep = NULL;
        double v = strtod(tok, &ep);
        if (ep == tok || *ep != '\0') return ST_ERR_TYPE;
        *(double *)dst = v;
        break;
    }
    default:
        return ST_ERR_TYPE;
    }
    return ST_OK;
}

/* 取字段的子描述表：优先静态表，其次惰性函数（STRUCT_DEFINE 生成类型） */
static const st_desc_t *st_child(const st_field_t *f)
{
    if (f->child != NULL) {
        return f->child;
    }
    return (f->child_fn != NULL) ? f->child_fn() : NULL;
}

/* 数组元素步长 */
static uint16_t st_elem_stride(const st_field_t *f)
{
    if (f->elem_type == VAR_OBJECT) {
        const st_desc_t *c = st_child(f);

        return (c != NULL) ? c->size : 0U;
    }
    if (f->elem_type == VAR_STRING) {
        return f->elem_size;
    }
    return st_type_size(f->elem_type);
}

static int st_parse_object(const st_desc_t *desc, void *obj, st_reader_t *r);

static int st_parse_array(const st_field_t *f, void *base, st_reader_t *r)
{
    char *arr = (char *)base + f->offset;
    uint16_t stride = st_elem_stride(f);
    const st_desc_t *child = st_child(f);
    uint16_t i;

    if (f->count == 0U || stride == 0U) {
        return ST_ERR_PARAM;
    }
    st_skip_ws(r);
    if (r->p >= r->end || *r->p != '[') {
        return ST_ERR_TYPE;
    }
    r->p++;
    if (r->depth >= ST_MAX_DEPTH) {
        return ST_ERR_DEPTH;
    }
    r->depth++;

    st_skip_ws(r);
    if (r->p < r->end && *r->p == ']') {
        r->p++;
        r->depth--;
        return ST_OK;
    }

    for (i = 0U; i < f->count; i++) {
        char *elem = arr + (uint32_t)i * stride;
        int rc;

        if (r->p < r->end && *r->p == 'n' &&
            st_match_lit(r, "null", 4U)) {
            rc = ST_OK;                 /* null 元素：保持原值 */
        } else if (f->elem_type == VAR_OBJECT) {
            if (child == NULL) {
                return ST_ERR_PARAM;
            }
            rc = st_parse_object(child, elem, r);
        } else {
            rc = st_parse_scalar(f->elem_type, elem, f->elem_size, r);
        }
        if (rc != ST_OK) {
            return rc;
        }
        st_skip_ws(r);
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        if (*r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (*r->p == ']') {
            r->p++;
            r->depth--;
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }

    /* 元素多于描述表容量：跳过剩余，返回 RANGE */
    st_skip_ws(r);
    if (r->p < r->end && *r->p == ']') {
        /* 循环只在“最后一个元素后吃到逗号”时才会走到这里 */
        r->p++;
        r->depth--;
        return ST_ERR_PARSE;
    }
    if (r->p < r->end && *r->p == ',') {
        r->p++;
        st_skip_ws(r);
    }
    for (;;) {
        int rc = st_skip_value(r);

        if (rc != ST_OK) {
            return rc;
        }
        st_skip_ws(r);
        if (r->p < r->end && *r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (r->p < r->end && *r->p == ']') {
            r->p++;
            r->depth--;
            return ST_ERR_RANGE;
        }
        return ST_ERR_PARSE;
    }
}

/* 变长数组（vec_t）：元素仅支持标量，解析时按需扩容 */
static int st_parse_vec(const st_field_t *f, void *base, st_reader_t *r)
{
    vec_t *v = (vec_t *)((char *)base + f->offset);
    uint16_t stride = st_type_size(f->elem_type);
    union {
        uint64_t u;
        int64_t  i;
        double   d;
        uint8_t  b[8];
    } elem;

    if (stride == 0U) {
        return ST_ERR_PARAM;
    }
    st_skip_ws(r);
    if (r->p >= r->end || *r->p != '[') {
        return ST_ERR_TYPE;
    }
    r->p++;
    if (r->depth >= ST_MAX_DEPTH) {
        return ST_ERR_DEPTH;
    }
    r->depth++;

    vec_deinit(v);
    if (vec_init(v, stride, 0U) != 0) {
        r->depth--;
        return ST_ERR_PARAM;
    }

    st_skip_ws(r);
    if (r->p < r->end && *r->p == ']') {
        r->p++;
        r->depth--;
        return ST_OK;
    }

    for (;;) {
        int rc;

        if (r->p < r->end && *r->p == 'n' &&
            st_match_lit(r, "null", 4U)) {
            memset(&elem, 0, sizeof(elem));     /* null 元素：零值 */
        } else {
            rc = st_parse_scalar(f->elem_type, &elem, stride, r);
            if (rc != ST_OK) {
                return rc;
            }
        }
        if (vec_push(v, &elem) != 0) {
            return ST_ERR_PARAM;
        }
        st_skip_ws(r);
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        if (*r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (*r->p == ']') {
            r->p++;
            r->depth--;
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }
}

/* 变长结构体数组（vec_t）：元素为子结构体，按需扩容 */
static int st_parse_vec_obj(const st_field_t *f, void *base, st_reader_t *r)
{
    vec_t *v = (vec_t *)((char *)base + f->offset);
    const st_desc_t *child = st_child(f);

    if (child == NULL || child->size == 0U) {
        return ST_ERR_PARAM;
    }
    st_skip_ws(r);
    if (r->p >= r->end || *r->p != '[') {
        return ST_ERR_TYPE;
    }
    r->p++;
    if (r->depth >= ST_MAX_DEPTH) {
        return ST_ERR_DEPTH;
    }
    r->depth++;

    vec_deinit(v);
    if (vec_init(v, child->size, 0U) != 0) {
        r->depth--;
        return ST_ERR_PARAM;
    }

    st_skip_ws(r);
    if (r->p < r->end && *r->p == ']') {
        r->p++;
        r->depth--;
        return ST_OK;
    }

    for (;;) {
        uint32_t idx = vec_size(v);
        int rc;

        /* 新增区域由 vec_resize 清零，元素缺失字段即零值 */
        if (vec_resize(v, idx + 1U) != 0) {
            return ST_ERR_PARAM;
        }
        if (r->p < r->end && *r->p == 'n' &&
            st_match_lit(r, "null", 4U)) {
            rc = ST_OK;                     /* null：保留零值元素 */
        } else {
            rc = st_parse_object(child, vec_at(v, idx), r);
            if (rc != ST_OK) {
                return rc;
            }
        }
        st_skip_ws(r);
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        if (*r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (*r->p == ']') {
            r->p++;
            r->depth--;
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }
}

static const st_field_t *st_find_field(const st_desc_t *desc, const char *key)
{
    uint16_t i;

    for (i = 0U; i < desc->count; i++) {
        if (strcmp(desc->fields[i].name, key) == 0) {
            return &desc->fields[i];
        }
    }
    return NULL;
}

static int st_parse_object(const st_desc_t *desc, void *obj, st_reader_t *r)
{
    if (desc == NULL || obj == NULL) {
        return ST_ERR_PARAM;
    }
    st_skip_ws(r);
    if (r->p >= r->end || *r->p != '{') {
        return ST_ERR_TYPE;
    }
    r->p++;
    if (r->depth >= ST_MAX_DEPTH) {
        return ST_ERR_DEPTH;
    }
    r->depth++;

    st_skip_ws(r);
    if (r->p < r->end && *r->p == '}') {
        r->p++;
        r->depth--;
        return ST_OK;
    }

    for (;;) {
        char key[64];
        int rc;
        const st_field_t *f;

        rc = st_parse_string(r, key, sizeof(key), false);
        if (rc == ST_ERR_PARSE) {
            return rc;
        }
        /* key 超长：当作未知字段跳过 */
        st_skip_ws(r);
        if (r->p >= r->end || *r->p != ':') {
            return ST_ERR_PARSE;
        }
        r->p++;
        st_skip_ws(r);

        f = (rc == ST_OK) ? st_find_field(desc, key) : NULL;
        if (f == NULL) {
            rc = st_skip_value(r);
        } else if (r->p < r->end && *r->p == 'n' &&
                   st_match_lit(r, "null", 4U)) {
            rc = ST_OK;                 /* null：不修改字段 */
        } else if (f->type == VAR_OBJECT) {
            const st_desc_t *child = st_child(f);

            if (child == NULL) {
                return ST_ERR_PARAM;
            }
            rc = st_parse_object(child, (char *)obj + f->offset, r);
        } else if (f->type == VAR_ARRAY) {
            if ((f->flags & ST_FIELD_VEC) != 0U) {
                rc = (f->elem_type == VAR_OBJECT)
                         ? st_parse_vec_obj(f, obj, r)
                         : st_parse_vec(f, obj, r);
            } else {
                rc = st_parse_array(f, obj, r);
            }
        } else {
            rc = st_parse_scalar(f->type, (char *)obj + f->offset,
                                 f->elem_size, r);
        }
        if (rc != ST_OK) {
            return rc;
        }

        st_skip_ws(r);
        if (r->p >= r->end) {
            return ST_ERR_PARSE;
        }
        if (*r->p == ',') {
            r->p++;
            st_skip_ws(r);
            continue;
        }
        if (*r->p == '}') {
            r->p++;
            r->depth--;
            return ST_OK;
        }
        return ST_ERR_PARSE;
    }
}

int struct_json_from_text_ex(const st_desc_t *desc, void *obj,
                             const char *text, uint32_t len, uint32_t flags)
{
    st_reader_t r;
    int rc;

    if (desc == NULL || obj == NULL || text == NULL) {
        return ST_ERR_PARAM;
    }
    if (len == 0U) {
        len = (uint32_t)strlen(text);
    }
    r.p = text;
    r.end = text + len;
    r.depth = 0U;
    r.truncate = ((flags & ST_F_TRUNCATE_STR) != 0U);

    rc = st_parse_object(desc, obj, &r);
    if (rc != ST_OK) {
        return rc;
    }
    st_skip_ws(&r);
    return (r.p == r.end) ? ST_OK : ST_ERR_PARSE;
}

int struct_json_from_text(const st_desc_t *desc, void *obj,
                          const char *text, uint32_t len)
{
    return struct_json_from_text_ex(desc, obj, text, len, 0U);
}

/* ============================== 输出端 ============================== */

typedef struct {
    char     *buf;
    uint32_t  cap;
    uint32_t  len;
    stream_t *out;
    bool      err;
} st_writer_t;

static void st_w_put(st_writer_t *w, const char *s, uint32_t n)
{
    if (w->err) {
        return;
    }
    if (w->out != NULL) {
        if (stream_write(w->out, s, n) != (int)n) {
            w->err = true;
        }
        return;
    }
    if (w->buf == NULL) {           /* 计数模式（struct_json_to_text） */
        w->len += n;
        return;
    }
    if (w->len + n + 1U > w->cap) {
        w->err = true;
        return;
    }
    memcpy(&w->buf[w->len], s, n);
    w->len += n;
}

static void st_w_putc(st_writer_t *w, char c)
{
    st_w_put(w, &c, 1U);
}

static void st_w_puts(st_writer_t *w, const char *s)
{
    st_w_put(w, s, (uint32_t)strlen(s));
}

static void st_w_u64(st_writer_t *w, uint64_t v)
{
    char tmp[21];
    uint32_t n = 0U;

    if (v == 0U) {
        st_w_putc(w, '0');
        return;
    }
    while (v > 0U && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (n > 0U) {
        st_w_putc(w, tmp[--n]);
    }
}

static void st_w_i64(st_writer_t *w, int64_t v)
{
    uint64_t u;

    if (v < 0) {
        st_w_putc(w, '-');
        u = (uint64_t)(-(v + 1)) + 1U;
    } else {
        u = (uint64_t)v;
    }
    st_w_u64(w, u);
}

/* 定点输出，最多 6 位小数并去掉末尾 0；NaN/Inf 输出 null */
static void st_w_double(st_writer_t *w, double v)
{
    bool neg;
    double a;
    uint64_t ip;
    uint32_t fp;
    char frac[6];
    int i;
    int last = 5;

    if (!(v >= -DBL_MAX && v <= DBL_MAX)) {
        st_w_puts(w, "null");
        return;
    }
    neg = (v < 0.0);
    a = neg ? -v : v;
    if (a >= 1.0e19) {
        st_w_puts(w, "null");
        return;
    }
    ip = (uint64_t)a;
    fp = (uint32_t)((a - (double)ip) * 1000000.0 + 0.5);
    if (fp >= 1000000U) {
        fp -= 1000000U;
        ip++;
    }
    if (neg && (ip != 0U || fp != 0U)) {
        st_w_putc(w, '-');
    }
    st_w_u64(w, ip);
    if (fp == 0U) {
        return;
    }
    for (i = 5; i >= 0; i--) {
        frac[i] = (char)('0' + (fp % 10U));
        fp /= 10U;
    }
    while (last > 0 && frac[last] == '0') {
        last--;
    }
    st_w_putc(w, '.');
    for (i = 0; i <= last; i++) {
        st_w_putc(w, frac[i]);
    }
}

static void st_w_string(st_writer_t *w, const char *s, uint32_t cap)
{
    uint32_t i;
    static const char hex[] = "0123456789abcdef";

    st_w_putc(w, '"');
    if (s != NULL) {
        for (i = 0U; i + 1U < cap && s[i] != '\0'; i++) {
            char c = s[i];

            switch (c) {
            case '"':  st_w_puts(w, "\\\""); break;
            case '\\': st_w_puts(w, "\\\\"); break;
            case '\b': st_w_puts(w, "\\b");  break;
            case '\f': st_w_puts(w, "\\f");  break;
            case '\n': st_w_puts(w, "\\n");  break;
            case '\r': st_w_puts(w, "\\r");  break;
            case '\t': st_w_puts(w, "\\t");  break;
            default:
                if ((unsigned char)c < 0x20U) {
                    char esc[6] = { '\\', 'u', '0', '0',
                                    hex[((unsigned char)c >> 4) & 0x0FU],
                                    hex[(unsigned char)c & 0x0FU] };
                    st_w_put(w, esc, 6U);
                } else {
                    st_w_putc(w, c);
                }
                break;
            }
        }
    }
    st_w_putc(w, '"');
}

static int st_write_object(st_writer_t *w, const st_desc_t *desc,
                           const void *obj);

static int st_write_field(st_writer_t *w, const st_field_t *f,
                          const void *obj)
{
    const char *base = (const char *)obj + f->offset;

    switch (f->type) {
    case VAR_BOOL:
        st_w_puts(w, (*(const bool *)base) ? "true" : "false");
        break;
    case VAR_INT8:   st_w_i64(w, *(const int8_t *)base);   break;
    case VAR_UINT8:  st_w_u64(w, *(const uint8_t *)base);  break;
    case VAR_INT16:  st_w_i64(w, *(const int16_t *)base);  break;
    case VAR_UINT16: st_w_u64(w, *(const uint16_t *)base); break;
    case VAR_INT32:  st_w_i64(w, *(const int32_t *)base);  break;
    case VAR_UINT32: st_w_u64(w, *(const uint32_t *)base); break;
    case VAR_INT64:  st_w_i64(w, *(const int64_t *)base);  break;
    case VAR_UINT64: st_w_u64(w, *(const uint64_t *)base); break;
    case VAR_FLOAT32: st_w_double(w, (double)*(const float *)base);  break;
    case VAR_FLOAT64: st_w_double(w, *(const double *)base);          break;
    case VAR_STRING:
        st_w_string(w, (const char *)base, f->elem_size);
        break;
    case VAR_OBJECT: {
        const st_desc_t *child = st_child(f);

        if (child == NULL) return ST_ERR_PARAM;
        return st_write_object(w, child, base);
    }
    case VAR_ARRAY: {
        uint16_t stride = st_elem_stride(f);
        const st_desc_t *child = st_child(f);
        uint16_t i;
        int rc;

        /* 变长数组 / 变长结构体数组：元素直接在 vec_t 中，按实际长度输出 */
        if ((f->flags & ST_FIELD_VEC) != 0U) {
            const vec_t *v = (const vec_t *)base;
            uint32_t n = vec_size(v);
            uint32_t k;

            if (f->elem_type == VAR_OBJECT) {
                if (child == NULL || (n > 0U && v->elem_size != child->size)) {
                    return ST_ERR_PARAM;
                }
            } else {
                uint16_t esz = st_type_size(f->elem_type);

                if (esz == 0U || (n > 0U && v->elem_size != esz)) {
                    return ST_ERR_PARAM;
                }
            }
            st_w_putc(w, '[');
            for (k = 0U; k < n; k++) {
                const char *elem = (const char *)vec_at(v, k);

                if (k > 0U) {
                    st_w_putc(w, ',');
                }
                if (f->elem_type == VAR_OBJECT) {
                    rc = st_write_object(w, child, elem);
                } else {
                    st_field_t tmp = *f;

                    tmp.type = f->elem_type;
                    tmp.offset = 0U;
                    tmp.flags = 0U;
                    rc = st_write_field(w, &tmp, elem);
                }
                if (rc != ST_OK) {
                    return rc;
                }
            }
            st_w_putc(w, ']');
            break;
        }

        if (f->count == 0U || stride == 0U) {
            return ST_ERR_PARAM;
        }
        st_w_putc(w, '[');
        for (i = 0U; i < f->count; i++) {
            const char *elem = base + (uint32_t)i * stride;

            if (i > 0U) {
                st_w_putc(w, ',');
            }
            if (f->elem_type == VAR_OBJECT) {
                if (child == NULL) return ST_ERR_PARAM;
                rc = st_write_object(w, child, elem);
                if (rc != ST_OK) return rc;
            } else if (f->elem_type == VAR_STRING) {
                st_w_string(w, elem, f->elem_size);
            } else {
                st_field_t tmp = *f;
                tmp.type = f->elem_type;
                tmp.offset = 0U;
                rc = st_write_field(w, &tmp, elem);
                if (rc != ST_OK) return rc;
            }
        }
        st_w_putc(w, ']');
        break;
    }
    default:
        return ST_ERR_PARAM;
    }
    return w->err ? ST_ERR_IO : ST_OK;
}

static int st_write_object(st_writer_t *w, const st_desc_t *desc,
                           const void *obj)
{
    uint16_t i;
    int rc;

    if (desc == NULL || obj == NULL) {
        return ST_ERR_PARAM;
    }
    st_w_putc(w, '{');
    for (i = 0U; i < desc->count; i++) {
        const st_field_t *f = &desc->fields[i];

        if (i > 0U) {
            st_w_putc(w, ',');
        }
        st_w_putc(w, '"');
        st_w_puts(w, f->name);
        st_w_puts(w, "\":");
        rc = st_write_field(w, f, obj);
        if (rc != ST_OK) {
            return rc;
        }
    }
    st_w_putc(w, '}');
    return w->err ? ST_ERR_IO : ST_OK;
}

int struct_json_to_buf(const st_desc_t *desc, const void *obj,
                       char *buf, uint32_t cap)
{
    st_writer_t w;
    int rc;

    if (desc == NULL || obj == NULL || buf == NULL || cap == 0U) {
        return ST_ERR_PARAM;
    }
    memset(&w, 0, sizeof(w));
    w.buf = buf;
    w.cap = cap;

    rc = st_write_object(&w, desc, obj);
    if (rc != ST_OK) {
        return (rc == ST_ERR_IO) ? ST_ERR_RANGE : rc;
    }
    if (w.err || w.len + 1U > cap) {
        return ST_ERR_RANGE;
    }
    buf[w.len] = '\0';
    return (int)w.len;
}

int struct_json_to_stream(const st_desc_t *desc, const void *obj, stream_t *out)
{
    st_writer_t w;
    int rc;

    if (desc == NULL || obj == NULL || out == NULL) {
        return ST_ERR_PARAM;
    }
    memset(&w, 0, sizeof(w));
    w.out = out;

    rc = st_write_object(&w, desc, obj);
    if (rc != ST_OK) {
        return rc;
    }
    return w.err ? ST_ERR_IO : ST_OK;
}

char *struct_json_to_text(const st_desc_t *desc, const void *obj)
{
    st_writer_t w;
    char *text;
    uint32_t cap;
    int rc;

    if (desc == NULL || obj == NULL) {
        return NULL;
    }

    /* 第一遍只计数，第二遍按精确容量写 */
    memset(&w, 0, sizeof(w));
    rc = st_write_object(&w, desc, obj);
    if (rc != ST_OK || w.err) {
        return NULL;
    }
    cap = w.len + 1U;
    text = (char *)ros_mem_malloc(cap);
    if (text == NULL) {
        return NULL;
    }
    memset(&w, 0, sizeof(w));
    w.buf = text;
    w.cap = cap;
    rc = st_write_object(&w, desc, obj);
    if (rc != ST_OK || w.err) {
        ros_mem_free(text);
        return NULL;
    }
    text[w.len] = '\0';
    return text;
}
