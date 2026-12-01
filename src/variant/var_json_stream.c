/*
 * var_json_stream.c - var_t 与 JSON 的流式互转（stream_t）
 *
 * 输出：递归遍历 var，复用 var_json_internal 的打印原语写入暂存区，
 *       暂存区达到 VAR_JSON_FLUSH_AT 即 ros_io_write 刷出，不构造整串文本。
 * 输入：逐字节读取，跟踪括号/字符串状态，凑够"一个完整 JSON 值"后
 *       交给 var_from_json_ex 解析。
 */

#include "var_json_stream.h"
#include "var_json.h"
#include "var_json_internal.h"

#include "ros_io.h"
#include "ros_mem.h"

/* 流式解析的累积缓冲上限（一次 JSON 值） */
#ifndef VAR_JSON_STREAM_MAX
#define VAR_JSON_STREAM_MAX  4096U
#endif

/* 暂存区达到该字节数就刷出 */
#define VAR_JSON_FLUSH_AT    256U

/* ============================== 输出 ============================== */

typedef struct {
    json_out_t staging;
    stream_t  *io;
    uint32_t   written;
    bool       err;
} json_stream_t;

/* 把暂存区写出，保留已分配的缓冲区供下次复用 */
static bool js_flush(json_stream_t *s)
{
    if (s->err) {
        return false;
    }
    if (s->staging.len == 0U) {
        return true;
    }
    if (s->io == NULL ||
        stream_write(s->io, s->staging.buf, s->staging.len) !=
            (int)s->staging.len) {
        s->err = true;
        return false;
    }
    s->written += s->staging.len;
    s->staging.len = 0U;
    if (s->staging.buf != NULL) {
        s->staging.buf[0] = '\0';
    }
    return true;
}

static bool js_after_put(json_stream_t *s)
{
    return (s->staging.len >= VAR_JSON_FLUSH_AT) ? js_flush(s) : true;
}

static bool js_put(json_stream_t *s, const char *p, uint32_t n)
{
    return json_out_put(&s->staging, p, n) && js_after_put(s);
}

static bool js_putc(json_stream_t *s, char c)
{
    return json_out_putc(&s->staging, c) && js_after_put(s);
}

static bool js_puts(json_stream_t *s, const char *p)
{
    return json_out_puts(&s->staging, p) && js_after_put(s);
}

static bool js_put_string(json_stream_t *s, const char *str)
{
    return json_out_put_string(&s->staging, str) && js_after_put(s);
}

static bool js_put_i64(json_stream_t *s, int64_t v)
{
    return json_out_put_i64(&s->staging, v) && js_after_put(s);
}

static bool js_put_u64(json_stream_t *s, uint64_t v)
{
    return json_out_put_u64(&s->staging, v) && js_after_put(s);
}

static bool js_put_double(json_stream_t *s, double v, uint32_t digits)
{
    return json_out_put_double(&s->staging, v, digits) && js_after_put(s);
}

static bool js_write(const var_t *v, json_stream_t *s, uint32_t depth);

static bool js_array_write(const vec_t *arr, json_stream_t *s, uint32_t depth)
{
    uint32_t i;

    if (arr->elem_size != sizeof(var_t)) {
        return false;
    }
    if (!js_putc(s, '[')) {
        return false;
    }
    for (i = 0U; i < arr->len; i++) {
        const var_t *elem = (const var_t *)vec_at(arr, i);

        if (i > 0U && !js_putc(s, ',')) {
            return false;
        }
        if (!js_write(elem, s, depth + 1U)) {
            return false;
        }
    }
    return js_putc(s, ']');
}

static bool js_object_write(const map_t *obj, json_stream_t *s, uint32_t depth)
{
    map_iter_t it;
    map_item_t item;
    bool first = true;

    if (!js_putc(s, '{')) {
        return false;
    }
    map_iter_begin(obj, &it);
    while (map_iter_next(&it, &item)) {
        if (!first && !js_putc(s, ',')) {
            return false;
        }
        first = false;
        if (!js_put_string(s, item.key) || !js_putc(s, ':')) {
            return false;
        }
        if (item.value != NULL) {
            if (!js_write((const var_t *)item.value, s, depth + 1U)) {
                return false;
            }
        } else if (!js_put(s, "null", 4U)) {
            return false;
        }
    }
    return js_putc(s, '}');
}

static bool js_write(const var_t *v, json_stream_t *s, uint32_t depth)
{
    if (v == NULL || depth > VAR_JSON_MAX_DEPTH) {
        return false;
    }

    switch (v->type) {
    case VAR_NONE:
        return js_put(s, "null", 4U);
    case VAR_BOOL:
        return js_puts(s, v->value.b ? "true" : "false");
    case VAR_INT8:
        return js_put_i64(s, v->value.i8);
    case VAR_UINT8:
        return js_put_u64(s, v->value.u8);
    case VAR_INT16:
        return js_put_i64(s, v->value.i16);
    case VAR_UINT16:
        return js_put_u64(s, v->value.u16);
    case VAR_INT32:
        return js_put_i64(s, v->value.i32);
    case VAR_UINT32:
        return js_put_u64(s, v->value.u32);
    case VAR_INT64:
        return js_put_i64(s, v->value.i64);
    case VAR_UINT64:
        return js_put_u64(s, v->value.u64);
    case VAR_FLOAT32:
        return js_put_double(s, (double)v->value.f32, 7U);
    case VAR_FLOAT64:
        return js_put_double(s, v->value.f64, 15U);
    case VAR_STRING:
        return js_put_string(s, (v->value.s != NULL) ? v->value.s : "");
    case VAR_ARRAY:
        return (v->value.arr != NULL)
                   ? js_array_write(v->value.arr, s, depth + 1U)
                   : js_put(s, "null", 4U);
    case VAR_OBJECT:
        return (v->value.obj != NULL)
                   ? js_object_write(v->value.obj, s, depth + 1U)
                   : js_put(s, "null", 4U);
    default:
        return false;
    }
}

int var_to_json_stream(const var_t *v, stream_t *out)
{
    json_stream_t s;
    bool ok;
    uint32_t written;

    if (out == NULL) {
        return -1;
    }
    s.staging.buf = NULL;
    s.staging.len = 0U;
    s.staging.cap = 0U;
    s.io = out;
    s.written = 0U;
    s.err = false;

    ok = js_write(v, &s, 0U) && js_flush(&s);
    written = s.written;
    ros_mem_free(s.staging.buf);
    return ok ? (int)written : -1;
}

/* ============================== 输入 ============================== */

static bool is_space_ch(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

bool var_from_json_stream(stream_t *in, var_t *out, char *strbuf,
                          uint32_t strcap)
{
    char *buf = NULL;
    uint32_t len = 0U;
    uint32_t cap = 0U;
    int32_t depth = 0;
    bool started = false;
    bool in_str = false;
    bool esc = false;
    bool container = false;
    bool done = false;
    bool ok;

    if (in == NULL || out == NULL) {
        return false;
    }

    for (;;) {
        uint8_t c;
        int n = stream_read(in, &c, 1U, 0U);

        if (n <= 0) {
            break;                          /* EOF / 暂无数据 */
        }
        if (!started) {
            if (is_space_ch((char)c)) {
                continue;
            }
            started = true;
            container = (c == '{' || c == '[');
        }

        /* 追加到累积缓冲（按需倍增，上限 VAR_JSON_STREAM_MAX） */
        if (len + 2U > cap) {
            uint32_t ncap = (cap == 0U) ? 64U : (cap * 2U);
            char *p;

            if (ncap > VAR_JSON_STREAM_MAX) {
                ncap = VAR_JSON_STREAM_MAX;
            }
            if (len + 2U > ncap) {
                break;                      /* 超出上限：按不完整处理 */
            }
            p = (char *)ros_mem_realloc(buf, ncap);
            if (p == NULL) {
                ros_mem_free(buf);
                return false;
            }
            buf = p;
            cap = ncap;
        }
        buf[len++] = (char)c;

        /* 状态机：字符串/转义/容器深度 */
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else if (c == '"') {
            in_str = true;
        } else if (c == '{' || c == '[') {
            depth++;
        } else if (c == '}' || c == ']') {
            depth--;
        }

        if (container) {
            if (depth == 0) {
                done = true;
                break;
            }
        } else if (!in_str && is_space_ch((char)c)) {
            done = true;                    /* 标量：遇到空白即结束 */
            break;
        }
    }

    if (buf != NULL) {
        buf[len] = '\0';
    }
    ok = (started && done && buf != NULL)
             ? var_from_json_ex(buf, out, strbuf, strcap)
             : false;
    ros_mem_free(buf);
    return ok;
}
