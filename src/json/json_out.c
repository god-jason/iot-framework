/*
 * json_out.c - JSON 流式序列化（stream_t）
 *
 * 容器状态机 + 可选暂存区，逐段写入 stream_t；
 * 自动处理逗号与对象键冒号，不构造整串文本。
 */

#include "json_out.h"
#include "strconv.h"

#include <string.h>

/* 共享的转义核心保持单份代码，避免被内联到两个调用点 */
#if defined(__GNUC__)
#define JSON_NOINLINE __attribute__((noinline))
#else
#define JSON_NOINLINE
#endif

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
    if (stream_write(s->io, p, n) != (int)n) {
        s->err = true;
        return false;
    }
    return true;
}

static inline bool out_putc(json_out_t *s, char c)
{
    return out_raw(s, &c, 1U);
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

static inline bool out_u64(json_out_t *s, uint64_t v)
{
    char tmp[21];
    int n = strconv_from_uint64(tmp, sizeof(tmp), v);

    return (n > 0) ? out_raw(s, tmp, (uint32_t)n) : false;
}

static inline bool out_i64(json_out_t *s, int64_t v)
{
    char tmp[22];
    int n = strconv_from_int64(tmp, sizeof(tmp), v);

    return (n > 0) ? out_raw(s, tmp, (uint32_t)n) : false;
}

/* 定点输出；非有限/超大值（strconv 返回 -1）输出 null */
static inline bool out_double(json_out_t *s, double v)
{
    char tmp[40];
    int n = strconv_from_double(tmp, sizeof(tmp), v);

    if (n < 0) {
        return out_raw(s, "null", 4U);
    }
    return out_raw(s, tmp, (uint32_t)n);
}

/*
 * 带转义的字符串核心：写入恰好 len 字节。
 * 连续的非转义字节合并为一次 stream_write，减少小包写入。
 */
static JSON_NOINLINE bool out_string_core(json_out_t *s, const char *str,
                                          uint32_t len)
{
    static const char hex[] = "0123456789abcdef";
    uint32_t i;
    uint32_t run = 0U;                      /* 连续非转义字节数 */

    if (!out_putc(s, '"')) {
        return false;
    }
    for (i = 0U; i < len; i++) {
        unsigned char c = (unsigned char)str[i];

        if (c == '"' || c == '\\' || c == '\b' || c == '\f' || c == '\n' ||
            c == '\r' || c == '\t' || c < 0x20U) {
            if (run > 0U) {
                if (!out_raw(s, str + (i - run), run)) {
                    return false;
                }
                run = 0U;
            }
            switch (c) {
            case '"':  if (!out_raw(s, "\\\"", 2U)) return false; break;
            case '\\': if (!out_raw(s, "\\\\", 2U)) return false; break;
            case '\b': if (!out_raw(s, "\\b", 2U)) return false; break;
            case '\f': if (!out_raw(s, "\\f", 2U)) return false; break;
            case '\n': if (!out_raw(s, "\\n", 2U)) return false; break;
            case '\r': if (!out_raw(s, "\\r", 2U)) return false; break;
            case '\t': if (!out_raw(s, "\\t", 2U)) return false; break;
            default: {
                char esc[6];

                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0x0FU];
                esc[5] = hex[c & 0x0FU];
                if (!out_raw(s, esc, 6U)) return false;
                break;
            }
            }
        } else {
            run++;
        }
    }
    if (run > 0U && !out_raw(s, str + (len - run), run)) {
        return false;
    }
    return out_putc(s, '"');
}

/* NUL 结尾字符串 */
static bool out_string(json_out_t *s, const char *str)
{
    return out_string_core(s, str, (uint32_t)strlen(str));
}

/* 定长字符数组：最多 cap-1 字节或遇 '\0' */
static bool out_string_cap(json_out_t *s, const char *str, uint32_t cap)
{
    uint32_t n = 0U;

    while (n + 1U < cap && str[n] != '\0') {
        n++;
    }
    return out_string_core(s, str, n);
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

static inline void out_value_done(json_out_t *s)
{
    if (s->depth == 0U) {
        s->done = true;
    }
}

static inline int out_result(json_out_t *s, bool ok)
{
    if (!ok) {
        return s->err ? JSON_OUT_ERR_IO : JSON_OUT_ERR_PARAM;
    }
    return JSON_OUT_OK;
}

int json_out_init(json_out_t *s, stream_t *io)
{
    if (s == NULL || io == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    memset(s, 0, sizeof(*s));
    s->io = io;
    return JSON_OUT_OK;
}

int json_out_deinit(json_out_t *s)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->err) {
        return JSON_OUT_ERR_IO;
    }
    /* 文档必须完整：所有容器已闭合、根值已结束 */
    if (s->depth != 0U || (s->started && !s->done)) {
        return JSON_OUT_ERR_PARAM;
    }
    return JSON_OUT_OK;
}

/* 容器进入/结束的公共实现 */
static int out_begin(json_out_t *s, uint8_t type, char open)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->done || s->depth >= JSON_OUT_MAX_DEPTH) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_putc(s, open)) {
        return out_result(s, false);
    }
    s->stack[s->depth].type = type;
    s->stack[s->depth].first = true;
    s->depth++;
    return JSON_OUT_OK;
}

static int out_end(json_out_t *s, uint8_t type, char close, bool check_key)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (s->depth == 0U || s->stack[s->depth - 1U].type != type) {
        return JSON_OUT_ERR_PARAM;
    }
    if (check_key && s->key_pending) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_putc(s, close)) {
        return out_result(s, false);
    }
    s->depth--;
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_object_begin(json_out_t *s)
{
    return out_begin(s, OUT_OBJ, '{');
}

int json_out_array_begin(json_out_t *s)
{
    return out_begin(s, OUT_ARR, '[');
}

int json_out_object_end(json_out_t *s)
{
    return out_end(s, OUT_OBJ, '}', true);
}

int json_out_array_end(json_out_t *s)
{
    return out_end(s, OUT_ARR, ']', false);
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
    if (s == NULL || str == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_string_cap(s, str, cap)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

int json_out_put_string_len(json_out_t *s, const char *str, uint32_t len)
{
    if (s == NULL || (str == NULL && len > 0U)) {
        return JSON_OUT_ERR_PARAM;
    }
    if (!out_value_start(s) || !out_string_core(s, str, len)) {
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
    if (!out_value_start(s) ||
        !out_raw(s, v ? "true" : "false", v ? 4U : 5U)) {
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
    if (!out_value_start(s) || !out_raw(s, "null", 4U)) {
        return out_result(s, false);
    }
    out_value_done(s);
    return JSON_OUT_OK;
}

/*
 * push_* 已在 json_out.h 中定义为 put_* 的 static inline 别名。
 */
