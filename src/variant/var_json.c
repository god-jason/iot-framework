/*
 * var_json.c - var_t 与 JSON 文本互转（基于 src/json 的 json_in / json_out）
 *
 * 序列化：递归调用 json_out_* 流式写出，ARRAY/OBJECT 深度受限；
 * 反序列化：json_in 回调构建 var_t，字符串写入调用方缓冲。
 *
 * 内存：
 *   - var_to_json 返回 ros_mem 分配文本，需 var_free_json 释放；
 *   - var_from_json_ex 的容器由 ros_mem 分配，归属 *out，用 var_free 释放；
 *     字符串顺序写入 strbuf（scalar 模式写到起始位置并截断）。
 */

#include "var_json.h"
#include "json_in.h"
#include "json_out.h"

#include "ros_mem.h"
#include "string_stream.h"
#include "strings.h"

#include <string.h>

#ifndef VAR_JSON_MAX_DEPTH
#define VAR_JSON_MAX_DEPTH JSON_OUT_MAX_DEPTH
#endif

static bool array_write(const vec_t *arr, json_out_t *o, uint32_t depth);
static bool var_json_write(const var_t *v, json_out_t *o, uint32_t depth);

/* ============================== var -> JSON ============================== */

static bool array_write(const vec_t *arr, json_out_t *o, uint32_t depth)
{
    uint32_t i;

    if (arr->elem_size != sizeof(var_t)) {
        return false;
    }
    if (json_out_array_begin(o) != JSON_OUT_OK) {
        return false;
    }
    for (i = 0U; i < arr->len; i++) {
        const var_t *elem = (const var_t *)vec_at(arr, i);

        if (!var_json_write(elem, o, depth + 1U)) {
            return false;
        }
    }
    return json_out_array_end(o) == JSON_OUT_OK;
}

static bool object_write(const map_t *obj, json_out_t *o, uint32_t depth)
{
    map_iter_t it;
    map_item_t item;

    if (json_out_object_begin(o) != JSON_OUT_OK) {
        return false;
    }
    map_iter_begin(obj, &it);
    while (map_iter_next(&it, &item)) {
        if (json_out_put_key(o, item.key) != JSON_OUT_OK) {
            return false;
        }
        if (item.value != NULL) {
            if (!var_json_write((const var_t *)item.value, o, depth + 1U)) {
                return false;
            }
        } else if (json_out_put_null(o) != JSON_OUT_OK) {
            return false;
        }
    }
    return json_out_object_end(o) == JSON_OUT_OK;
}

static bool var_json_write(const var_t *v, json_out_t *o, uint32_t depth)
{
    if (v == NULL || depth > VAR_JSON_MAX_DEPTH) {
        return false;
    }

    switch (v->type) {
    case VAR_NONE:
        return json_out_put_null(o) == JSON_OUT_OK;
    case VAR_BOOL:
        return json_out_put_boolean(o, v->value.b) == JSON_OUT_OK;
    case VAR_INT8:
        return json_out_put_int(o, v->value.i8) == JSON_OUT_OK;
    case VAR_UINT8:
        return json_out_put_uint(o, v->value.u8) == JSON_OUT_OK;
    case VAR_INT16:
        return json_out_put_int(o, v->value.i16) == JSON_OUT_OK;
    case VAR_UINT16:
        return json_out_put_uint(o, v->value.u16) == JSON_OUT_OK;
    case VAR_INT32:
        return json_out_put_int(o, v->value.i32) == JSON_OUT_OK;
    case VAR_UINT32:
        return json_out_put_uint(o, v->value.u32) == JSON_OUT_OK;
    case VAR_INT64:
        return json_out_put_int(o, v->value.i64) == JSON_OUT_OK;
    case VAR_UINT64:
        return json_out_put_uint(o, v->value.u64) == JSON_OUT_OK;
    case VAR_FLOAT32:
        return json_out_put_number(o, (double)v->value.f32) == JSON_OUT_OK;
    case VAR_FLOAT64:
        return json_out_put_number(o, v->value.f64) == JSON_OUT_OK;
    case VAR_STRING:
        return json_out_put_string(o, (v->value.s != NULL) ? v->value.s : "") == JSON_OUT_OK;
    case VAR_ARRAY:
        return (v->value.arr != NULL)
                   ? array_write(v->value.arr, o, depth + 1U)
                   : json_out_put_null(o) == JSON_OUT_OK;
    case VAR_OBJECT:
        return (v->value.obj != NULL)
                   ? object_write(v->value.obj, o, depth + 1U)
                   : json_out_put_null(o) == JSON_OUT_OK;
    default:
        return false;
    }
}

char *var_to_json(const var_t *v)
{
    stream_t io;
    json_out_t o;
    string_stream_t ss;
    uint32_t need = 0U;
    char *text;

    if (v == NULL) {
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
    if (!var_json_write(v, &o, 0U) ||
        json_out_deinit(&o) != JSON_OUT_OK) {
        return NULL;
    }

    /* 第二遍：按精确容量写入 */
    text = (char *)ros_mem_malloc(need + 1U);
    if (text == NULL) {
        return NULL;
    }
    if (string_stream_open_write(&ss, text, need + 1U) != 0 ||
        json_out_init(&o, (stream_t *)&ss, NULL, 0U) != JSON_OUT_OK ||
        !var_json_write(v, &o, 0U) ||
        json_out_deinit(&o) != JSON_OUT_OK) {
        ros_mem_free(text);
        return NULL;
    }
    return text;
}

void var_free_json(char *text)
{
    ros_mem_free(text);
}

/* ============================== 反序列化 ============================== */

#define VJ_STR_MAX   256U   /* json_in 字符串解码缓冲 */
#define VJ_KEY_MAX   64U    /* 对象键缓冲 */

typedef struct {
    var_t   *out;
    char    *strbuf;
    uint32_t strcap;
    uint32_t used;          /* ex 模式：strbuf 已用字节 */
    bool     ex;            /* 完整解析语义（容器 + 整数降级） */
    bool     containers;    /* 是否允许 {} / [] */
    var_t    stack[VAR_JSON_MAX_DEPTH];
    uint32_t depth;
    char     keys[VAR_JSON_MAX_DEPTH][VJ_KEY_MAX];
    bool     has_key[VAR_JSON_MAX_DEPTH];
    bool     root_set;
    bool     err;
} vj_ctx_t;

static bool vj_attach(vj_ctx_t *c, var_t *val)
{
    var_t *parent;

    if (c->depth == 0U) {
        if (c->root_set) {
            return false;
        }
        *c->out = *val;
        c->root_set = true;
        return true;
    }
    parent = &c->stack[c->depth - 1U];
    if (parent->type == VAR_OBJECT) {
        uint32_t pi = c->depth - 1U;

        if (!c->has_key[pi]) {
            return false;
        }
        if (!var_object_put_var(parent, c->keys[pi], val)) {
            return false;
        }
        c->has_key[pi] = false;
        return true;
    }
    if (parent->type == VAR_ARRAY) {
        return var_array_push_var(parent, val);
    }
    return false;
}

static void vj_on_object(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (!c->containers || c->depth >= VAR_JSON_MAX_DEPTH) {
        c->err = true;
        return;
    }
    if (var_object_new(&c->stack[c->depth]) == NULL) {
        c->err = true;
        return;
    }
    c->has_key[c->depth] = false;
    c->depth++;
}

static void vj_on_array(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (!c->containers || c->depth >= VAR_JSON_MAX_DEPTH) {
        c->err = true;
        return;
    }
    if (var_array_new(&c->stack[c->depth]) == NULL) {
        c->err = true;
        return;
    }
    c->has_key[c->depth] = false;
    c->depth++;
}

static void vj_on_member(void *p, const char *key)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (c->depth == 0U || c->depth > VAR_JSON_MAX_DEPTH) {
        return;
    }
    str_copy(c->keys[c->depth - 1U], VJ_KEY_MAX, key);
    c->has_key[c->depth - 1U] = true;
}

static void vj_close(vj_ctx_t *c)
{
    var_t val;

    if (c->depth == 0U) {
        c->err = true;
        return;
    }
    c->depth--;
    val = c->stack[c->depth];
    memset(&c->stack[c->depth], 0, sizeof(var_t));
    c->has_key[c->depth] = false;

    if (!vj_attach(c, &val)) {
        c->err = true;
        var_free(&val);
        return;
    }
    if (c->depth > 0U) {
        var_free(&val);                 /* 已深拷贝进父容器 */
    }
}

static void vj_on_object_end(void *p)
{
    vj_close((vj_ctx_t *)p);
}

static void vj_on_array_end(void *p)
{
    vj_close((vj_ctx_t *)p);
}

static void vj_on_string(void *p, const char *str)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;
    const char *ptr;
    size_t n = strlen(str);

    if (c->ex) {
        if (c->strbuf == NULL ||
            c->used + (uint32_t)n + 1U > c->strcap) {
            c->err = true;
            return;
        }
        memcpy(&c->strbuf[c->used], str, n + 1U);
        ptr = &c->strbuf[c->used];
        c->used += (uint32_t)n + 1U;
    } else {
        if (c->strbuf == NULL || c->strcap == 0U) {
            c->err = true;
            return;
        }
        str_copy(c->strbuf, c->strcap, str);   /* 截断 */
        ptr = c->strbuf;
    }
    var_set_string(&v, ptr);
    if (!vj_attach(c, &v)) {
        c->err = true;
    }
}

/* 数字文本 -> var：scalar 模式 int32 -> float32；ex 模式 int32 -> int64 -> uint64 -> float32 */
static bool vj_set_number(vj_ctx_t *c, const char *raw, var_t *v)
{
    const char *p = raw;
    uint64_t mag = 0U;
    bool neg = false;
    bool is_float = false;
    bool overflow = false;

    if (*p == '-') {
        neg = true;
        p++;
    }
    if (*p < '0' || *p > '9') {
        return false;
    }
    while (*p >= '0' && *p <= '9') {
        uint32_t d = (uint32_t)(*p - '0');

        if (mag > (UINT64_MAX - d) / 10U) {
            overflow = true;
        } else {
            mag = mag * 10U + d;
        }
        p++;
    }
    if (*p == '.') {
        is_float = true;
        p++;
        if (*p < '0' || *p > '9') {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
    }
    if (*p == 'e' || *p == 'E') {
        is_float = true;
        p++;
        if (*p == '+' || *p == '-') {
            p++;
        }
        if (*p < '0' || *p > '9') {
            return false;
        }
        while (*p >= '0' && *p <= '9') {
            p++;
        }
    }
    if (*p != '\0') {
        return false;
    }

    if (!is_float && !overflow) {
        if (neg) {
            if (mag <= 2147483648ULL) {
                var_set_int32(v, (mag == 2147483648ULL)
                                     ? INT32_MIN
                                     : -(int32_t)mag);
                return true;
            }
            if (c->ex && mag <= 9223372036854775808ULL) {
                var_set_int64(v, (mag == 9223372036854775808ULL)
                                     ? INT64_MIN
                                     : (int64_t)(0U - mag));
                return true;
            }
        } else {
            if (mag <= 2147483647ULL) {
                var_set_int32(v, (int32_t)mag);
                return true;
            }
            if (c->ex) {
                if (mag <= 9223372036854775807ULL) {
                    var_set_int64(v, (int64_t)mag);
                    return true;
                }
                var_set_uint64(v, mag);
                return true;
            }
        }
    }

    {
        float f;

        if (!str_parse_float(raw, &f)) {
            return false;
        }
        var_set_float32(v, f);
        return true;
    }
}

static void vj_on_number(void *p, const char *raw, double value)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    (void)value;
    if (!vj_set_number(c, raw, &v)) {
        c->err = true;
        return;
    }
    if (!vj_attach(c, &v)) {
        c->err = true;
    }
}

static void vj_on_boolean(void *p, bool value)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    var_set_bool(&v, value);
    if (!vj_attach(c, &v)) {
        c->err = true;
    }
}

static void vj_on_null(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    var_init(&v);
    if (!vj_attach(c, &v)) {
        c->err = true;
    }
}

static const json_in_cb_t s_vj_cb = {
    vj_on_object, vj_on_object_end, vj_on_array, vj_on_array_end,
    vj_on_member, NULL, vj_on_string, vj_on_number, vj_on_boolean, vj_on_null
};

static bool var_json_parse_stream(stream_t *in, var_t *out, char *strbuf,
                                  uint32_t strcap, bool allow_containers,
                                  bool ex_numbers)
{
    vj_ctx_t c;
    json_in_t ji;
    var_t tmp;
    int st;
    char decode[VJ_STR_MAX];

    if (in == NULL || out == NULL) {
        return false;
    }
    memset(&c, 0, sizeof(c));
    var_init(&tmp);
    c.out = &tmp;
    c.strbuf = strbuf;
    c.strcap = strcap;
    c.ex = ex_numbers;
    c.containers = allow_containers;

    if (json_in_init(&ji, in, &s_vj_cb, &c, decode, sizeof(decode)) !=
        JSON_IN_OK) {
        return false;
    }
    st = json_in_read(&ji, STREAM_NO_WAIT);

    if (c.err || st != JSON_IN_DONE) {
        while (c.depth > 0U) {
            c.depth--;
            var_free(&c.stack[c.depth]);
        }
        var_free(&tmp);
        return false;
    }
    *out = tmp;
    return true;
}

/* ============================== 文本入口 ============================== */

/* 剩余部分是否全为 JSON 空白 */
static bool vj_text_rest_blank(const string_stream_t *ss)
{
    uint32_t i;

    for (i = ss->pos; i < ss->len; i++) {
        char c = ss->buf[i];

        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return false;
        }
    }
    return true;
}

bool var_from_json(const char *text, var_t *out, char *strbuf, uint32_t strcap)
{
    string_stream_t ss;
    var_t tmp;

    if (text == NULL || out == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, text, (uint32_t)strlen(text)) != 0) {
        return false;
    }
    if (!var_json_parse_stream((stream_t *)&ss, &tmp, strbuf, strcap,
                               false, false)) {
        return false;
    }
    if (!vj_text_rest_blank(&ss)) {
        var_free(&tmp);
        return false;                   /* 只允许一个 JSON 值 */
    }
    *out = tmp;
    return true;
}

bool var_from_json_ex(const char *text, var_t *out, char *strbuf,
                      uint32_t strcap)
{
    string_stream_t ss;
    var_t tmp;

    if (text == NULL || out == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, text, (uint32_t)strlen(text)) != 0) {
        return false;
    }
    if (!var_json_parse_stream((stream_t *)&ss, &tmp, strbuf, strcap,
                               true, true)) {
        return false;
    }
    if (!vj_text_rest_blank(&ss)) {
        var_free(&tmp);
        return false;
    }
    *out = tmp;
    return true;
}

/* ============================== 流式接口 ============================== */

/* 计数并转发写入 */
typedef struct {
    stream_t *dst;
    uint32_t  written;
} vjs_count_t;

static int vjs_count_write(stream_t *s, const void *p, uint32_t n)
{
    vjs_count_t *c = (vjs_count_t *)s->user;
    int r = stream_write(c->dst, p, n);

    if (r < 0) {
        return -1;
    }
    c->written += (uint32_t)r;
    return r;
}

int var_to_json_stream(const var_t *v, stream_t *out)
{
    json_out_t o;
    stream_t io;
    vjs_count_t c;
    char stage[128];
    bool ok;

    if (out == NULL) {
        return -1;
    }
    c.dst = out;
    c.written = 0U;
    io.read = NULL;
    io.write = vjs_count_write;
    io.close = NULL;
    io.user = &c;

    if (json_out_init(&o, &io, stage, sizeof(stage)) != JSON_OUT_OK) {
        return -1;
    }
    ok = var_json_write(v, &o, 0U) &&
         json_out_deinit(&o) == JSON_OUT_OK;
    return ok ? (int)c.written : -1;
}

bool var_from_json_stream(stream_t *in, var_t *out, char *strbuf,
                          uint32_t strcap)
{
    return var_json_parse_stream(in, out, strbuf, strcap, true, true);
}
