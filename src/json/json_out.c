/*
 * json_out.c - JSON 流式序列化（stream_t）
 *
 * 容器状态机 + 可选暂存区，逐段写入 stream_t；
 * 自动处理逗号与对象键冒号，不构造整串文本。
 */

#include "json_out.h"

#include <math.h>
#include <string.h>

/* ============================== 输出 ============================== */

enum {
    OUT_OBJ = 0U,
    OUT_ARR = 1U
};

static bool out_raw(json_out_t *s, const char *p, uint32_t n)
{
    if (s->err) {
        return false;
    }
    if (s->buf != NULL && s->cap > 0U) {
        while (n > 0U) {
            uint32_t room = s->cap - s->len;
            uint32_t k = (n < room) ? n : room;

            if (k > 0U) {
                memcpy(&s->buf[s->len], p, k);
                s->len += k;
                p += k;
                n -= k;
            }
            if (s->len == s->cap) {
                if (stream_write(s->io, s->buf, s->len) != (int)s->len) {
                    s->err = true;
                    return false;
                }
                s->len = 0U;
            }
        }
        return true;
    }
    if (stream_write(s->io, p, n) != (int)n) {
        s->err = true;
        return false;
    }
    return true;
}

static bool out_putc(json_out_t *s, char c)
{
    return out_raw(s, &c, 1U);
}

static bool out_puts(json_out_t *s, const char *str)
{
    return out_raw(s, str, (uint32_t)strlen(str));
}

int json_out_put_raw(json_out_t *s, const char *p, uint32_t n)
{
    if (s == NULL || (p == NULL && n > 0U)) {
        return JSON_OUT_ERR_PARAM;
    }
    return out_raw(s, p, n) ? JSON_OUT_OK : JSON_OUT_ERR_IO;
}

int json_out_putc(json_out_t *s, char c)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    return out_putc(s, c) ? JSON_OUT_OK : JSON_OUT_ERR_IO;
}

static bool out_u64(json_out_t *s, uint64_t v)
{
    char tmp[21];
    uint32_t n = 0U;

    if (v == 0U) {
        return out_putc(s, '0');
    }
    while (v > 0U && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10U));
        v /= 10U;
    }
    while (n > 0U) {
        if (!out_putc(s, tmp[--n])) {
            return false;
        }
    }
    return true;
}

static bool out_i64(json_out_t *s, int64_t v)
{
    uint64_t u;

    if (v < 0) {
        if (!out_putc(s, '-')) {
            return false;
        }
        u = (uint64_t)(-(v + 1)) + 1U;
    } else {
        u = (uint64_t)v;
    }
    return out_u64(s, u);
}

/* 定点输出，最多 6 位小数并去掉末尾 0；NaN/Inf/超大值输出 null */
static bool out_double(json_out_t *s, double v)
{
    char tmp[40];
    char frac[6];
    char ib[20];
    uint32_t p = 0U;
    uint32_t ip_n = 0U;
    uint64_t ip;
    uint32_t fp;
    bool neg;
    double a;
    int i;
    int last = 5;

    if (!isfinite(v) || v >= 1.0e19 || v <= -1.0e19) {
        return out_puts(s, "null");
    }
    neg = (v < 0.0);
    a = neg ? -v : v;
    ip = (uint64_t)a;
    fp = (uint32_t)((a - (double)ip) * 1000000.0 + 0.5);
    if (fp >= 1000000U) {
        fp -= 1000000U;
        ip += 1U;
    }
    for (i = 5; i >= 0; i--) {
        frac[i] = (char)('0' + (fp % 10U));
        fp /= 10U;
    }
    while (last >= 0 && frac[last] == '0') {
        last--;
    }

    if (neg) {
        tmp[p++] = '-';
    }
    if (ip == 0U) {
        ib[ip_n++] = '0';
    } else {
        while (ip > 0U && ip_n < sizeof(ib)) {
            ib[ip_n++] = (char)('0' + (ip % 10U));
            ip /= 10U;
        }
    }
    while (ip_n > 0U) {
        tmp[p++] = ib[--ip_n];
    }
    if (last >= 0) {
        tmp[p++] = '.';
        for (i = 0; i <= last; i++) {
            tmp[p++] = frac[i];
        }
    }
    return out_raw(s, tmp, p);
}

static bool out_string(json_out_t *s, const char *str)
{
    static const char hex[] = "0123456789abcdef";
    const unsigned char *p = (const unsigned char *)str;

    if (!out_putc(s, '"')) {
        return false;
    }
    for (; *p != 0U; p++) {
        unsigned char c = *p;
        char esc[6];

        switch (c) {
        case '"':  if (!out_raw(s, "\\\"", 2U)) return false; break;
        case '\\': if (!out_raw(s, "\\\\", 2U)) return false; break;
        case '\b': if (!out_raw(s, "\\b", 2U)) return false; break;
        case '\f': if (!out_raw(s, "\\f", 2U)) return false; break;
        case '\n': if (!out_raw(s, "\\n", 2U)) return false; break;
        case '\r': if (!out_raw(s, "\\r", 2U)) return false; break;
        case '\t': if (!out_raw(s, "\\t", 2U)) return false; break;
        default:
            if (c < 0x20U) {
                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0x0FU];
                esc[5] = hex[c & 0x0FU];
                if (!out_raw(s, esc, 6U)) return false;
            } else if (!out_putc(s, (char)c)) {
                return false;
            }
            break;
        }
    }
    return out_putc(s, '"');
}

/* 值开始：处理根值唯一性、对象键、数组分隔符 */
static bool out_value_start(json_out_t *s)
{
    if (s->err) {
        return false;
    }
    if (s->depth == 0U) {
        if (s->started) {
            return false;
        }
        s->started = true;
        return true;
    }
    {
        json_out_frame_t *f = &s->stack[s->depth - 1U];

        if (f->type == OUT_OBJ) {
            if (!s->key_pending) {
                return false;
            }
            s->key_pending = false;
            return true;
        }
        if (!f->first) {
            if (!out_putc(s, ',')) {
                return false;
            }
        }
        f->first = false;
        return true;
    }
}

static void out_value_done(json_out_t *s)
{
    if (s->depth == 0U) {
        s->done = true;
    }
}

static int out_result(json_out_t *s, bool ok)
{
    if (!ok) {
        return s->err ? JSON_OUT_ERR_IO : JSON_OUT_ERR_PARAM;
    }
    return JSON_OUT_OK;
}

int json_out_init(json_out_t *s, stream_t *io,
                         char *buf, uint32_t cap)
{
    if (s == NULL || io == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    memset(s, 0, sizeof(*s));
    s->io = io;
    s->buf = (cap > 0U) ? buf : NULL;
    s->cap = (cap > 0U) ? cap : 0U;
    return JSON_OUT_OK;
}

int json_out_flush(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->err) {
        return JSON_OUT_ERR_IO;
    }
    if (s->buf != NULL && s->len > 0U) {
        if (stream_write(s->io, s->buf, s->len) != (int)s->len) {
            s->err = true;
            return JSON_OUT_ERR_IO;
        }
        s->len = 0U;
    }
    return JSON_OUT_OK;
}

int json_out_deinit(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    return json_out_flush(s);
}

int json_out_object_begin(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->done || s->depth >= JSON_OUT_MAX_DEPTH) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_putc(s, '{')) {
        return out_result(s, false);
    }
    s->stack[s->depth].type = OUT_OBJ;
    s->stack[s->depth].first = true;
    s->depth++;
    return JSON_OUT_OK;
}

int json_out_array_begin(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->done || s->depth >= JSON_OUT_MAX_DEPTH) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_putc(s, '[')) {
        return out_result(s, false);
    }
    s->stack[s->depth].type = OUT_ARR;
    s->stack[s->depth].first = true;
    s->depth++;
    return JSON_OUT_OK;
}

int json_out_object_end(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->depth == 0U ||
        s->stack[s->depth - 1U].type != OUT_OBJ ||
        s->key_pending) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_putc(s, '}')) {
        return out_result(s, false);
    }
    s->depth--;
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_array_end(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->depth == 0U || s->stack[s->depth - 1U].type != OUT_ARR) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_putc(s, ']')) {
        return out_result(s, false);
    }
    s->depth--;
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_key(json_out_t *s, const char *key)
{
    json_out_frame_t *f;

    if (s == NULL || key == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->err) {
        return JSON_OUT_ERR_IO;
    }
    if (s->done || s->depth == 0U) {
        return JSON_OUT_ERR_PARAM;
    }
    f = &s->stack[s->depth - 1U];
    if (f->type != OUT_OBJ || s->key_pending) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!f->first) {
        if (!out_putc(s, ',')) {
            return JSON_OUT_ERR_IO;
        }
    }
    f->first = false;
    if (!out_string(s, key) || !out_putc(s, ':')) {
        return JSON_OUT_ERR_IO;
    }
    s->key_pending = true;
    return JSON_OUT_OK;
}

int json_out_put_string(json_out_t *s, const char *str)
{
    if (s == NULL || str == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_string(s, str)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_string_n(json_out_t *s, const char *str, uint32_t cap)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t i;

    if (s == NULL || str == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s)) {
        return out_result(s, false);
    }
    if (!out_putc(s, '"')) {
        return out_result(s, false);
    }
    for (i = 0U; i + 1U < cap && str[i] != '\0'; i++) {
        unsigned char c = (unsigned char)str[i];
        char esc[6];

        switch (c) {
        case '"':  if (!out_raw(s, "\\\"", 2U)) return out_result(s, false); break;
        case '\\': if (!out_raw(s, "\\\\", 2U)) return out_result(s, false); break;
        case '\b': if (!out_raw(s, "\\b", 2U)) return out_result(s, false); break;
        case '\f': if (!out_raw(s, "\\f", 2U)) return out_result(s, false); break;
        case '\n': if (!out_raw(s, "\\n", 2U)) return out_result(s, false); break;
        case '\r': if (!out_raw(s, "\\r", 2U)) return out_result(s, false); break;
        case '\t': if (!out_raw(s, "\\t", 2U)) return out_result(s, false); break;
        default:
            if (c < 0x20U) {
                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0x0FU];
                esc[5] = hex[c & 0x0FU];
                if (!out_raw(s, esc, 6U)) return out_result(s, false);
            } else if (!out_putc(s, (char)c)) {
                return out_result(s, false);
            }
            break;
        }
    }
    if (!out_putc(s, '"')) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_number(json_out_t *s, double v)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_double(s, v)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_int(json_out_t *s, int64_t v)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_i64(s, v)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_uint(json_out_t *s, uint64_t v)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_u64(s, v)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_boolean(json_out_t *s, bool v)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_puts(s, v ? "true" : "false")) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_null(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_puts(s, "null")) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

/* push_*：与 put_* 行为一致，按数组元素语义命名 */
int json_out_push_string(json_out_t *s, const char *str)
{
    return json_out_put_string(s, str);
}

int json_out_push_number(json_out_t *s, double v)
{
    return json_out_put_number(s, v);
}

int json_out_push_int(json_out_t *s, int64_t v)
{
    return json_out_put_int(s, v);
}

int json_out_push_uint(json_out_t *s, uint64_t v)
{
    return json_out_put_uint(s, v);
}

int json_out_push_boolean(json_out_t *s, bool v)
{
    return json_out_put_boolean(s, v);
}

int json_out_push_null(json_out_t *s)
{
    return json_out_put_null(s);
}

