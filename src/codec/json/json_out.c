/*
 * json_out.c - JSON 流式序列化（stream_t）
 *
 * 容器状态机 + 可选暂存区，逐段写入 stream_t；
 * 自动处理逗号与对象键冒号，不构造整串文本。
 */

#include "json_out.h"
#include "libc/libc.h"

#include <math.h>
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

/*
 * 底层写出口：一旦出错进入粘滞错误态，后续写入全部短路返回 false。
 * 期望一次写入恰好 n 字节，短写按 IO 错误处理（流不保证重试语义）。
 */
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

/* 写单个字符的便捷封装。 */
static inline bool out_putc(json_out_t *s, char c)
{
    return out_raw(s, &c, 1U);
}

/*
 * 追加一段原始字节（不转义、不加引号），供调用方嵌入已序列化片段。
 * 返回 JSON_OUT_ERR_PARAM（参数非法）或 JSON_OUT_ERR_IO（含粘滞错误）。
 */
int json_out_put_raw(json_out_t *s, const char *p, uint32_t n)
{
    if (s == NULL || (p == NULL && n > 0U)) {
        return JSON_OUT_ERR_PARAM;
    }
    return out_raw(s, p, n) ? JSON_OUT_OK : JSON_OUT_ERR_IO;
}

/* 追加单个原始字符（不转义）。 */
int json_out_putc(json_out_t *s, char c)
{
    if (s == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    return out_putc(s, c) ? JSON_OUT_OK : JSON_OUT_ERR_IO;
}

/* 逆序数字串翻转后一次写出，返回 out_raw 结果。 */
static bool out_digits(json_out_t *s, char *tmp, uint32_t n)
{
    uint32_t i;

    for (i = 0U; i < n / 2U; i++) {
        char c = tmp[i];

        tmp[i] = tmp[n - 1U - i];
        tmp[n - 1U - i] = c;
    }
    return out_raw(s, tmp, n);
}

/* 无符号整数输出：21 字节足以容纳 uint64 十进制最长形式。 */
static inline bool out_u64(json_out_t *s, uint64_t v)
{
    char tmp[21];
    uint32_t n = 0U;

    do {
        tmp[n++] = (char)('0' + (uint32_t)(v % 10U));
        v /= 10U;
    } while (v != 0U);
    return out_digits(s, tmp, n);
}

/* 有符号整数输出：22 字节容纳符号位 + 最长 20 位数字。 */
static inline bool out_i64(json_out_t *s, int64_t v)
{
    char tmp[22];
    uint32_t n = 0U;
    uint64_t mag = (v < 0) ? ((uint64_t)(-(v + 1)) + 1U) : (uint64_t)v;

    do {
        tmp[n++] = (char)('0' + (uint32_t)(mag % 10U));
        mag /= 10U;
    } while (mag != 0U);
    if (v < 0) {
        tmp[n++] = '-';
    }
    return out_digits(s, tmp, n);
}

/* 定点输出（最多 6 位小数，去掉末尾 0）；非有限/超大值输出 null */
static inline bool out_double(json_out_t *s, double v)
{
    double a;
    uint64_t ip;
    uint32_t fp;
    char frac[7];
    int last = 5;
    int i;

    if (!isfinite(v) || v >= 1.0e19 || v <= -1.0e19) {
        return out_raw(s, "null", 4U);
    }
    if (v < 0.0) {
        if (!out_putc(s, '-')) {
            return false;
        }
        a = -v;
    } else {
        a = v;
    }
    ip = (uint64_t)a;
    fp = (uint32_t)((a - (double)ip) * 1000000.0 + 0.5);
    if (fp >= 1000000U) {
        fp -= 1000000U;
        ip += 1U;
    }
    for (i = 5; i >= 0; i--) {
        frac[1 + i] = (char)('0' + (fp % 10U));
        fp /= 10U;
    }
    while (last >= 0 && frac[1 + last] == '0') {
        last--;
    }
    if (!out_u64(s, ip)) {
        return false;
    }
    if (last >= 0) {
        frac[0] = '.';
        return out_raw(s, frac, (uint32_t)last + 2U);
    }
    return true;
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

/* 值结束时：仅当处于根层（depth==0）才标记整份文档完成。 */
static inline void out_value_done(json_out_t *s)
{
    if (s->depth == 0U) {
        s->done = true;
    }
}

/*
 * 把内部 bool 结果映射为公共错误码：
 *   - 失败时若有粘滞 IO 错误则报 ERR_IO，否则是调用顺序误用 ERR_PARAM；
 *   - 成功一律 OK。
 */
static inline int out_result(json_out_t *s, bool ok)
{
    if (!ok) {
        return s->err ? JSON_OUT_ERR_IO : JSON_OUT_ERR_PARAM;
    }
    return JSON_OUT_OK;
}

/*
 * 初始化输出器：清零全部状态（depth/first/key_pending/done/err）并绑定流。
 * 输出器不持有任何堆内存，无需 deinit 释放；deinit 只做完整性检查。
 */
int json_out_init(json_out_t *s, stream_t *io)
{
    if (s == NULL || io == NULL) {
        return JSON_OUT_ERR_PARAM;
    }
    memset(s, 0, sizeof(*s));
    s->io = io;
    return JSON_OUT_OK;
}

/*
 * 结束输出并校验文档完整性：此前不应有 IO 错误，所有容器需闭合，
 * 且已开始根值时必须已结束。未写入任何值时也视为合法（空文档）。
 * 返回 JSON_OUT_ERR_PARAM 表示调用方少写了闭合符或漏写值。
 */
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
/*
 * 容器进入/结束的公共实现。
 * 先走 out_value_start（处理根值唯一性、对象键、数组逗号），再写开括号，
 * 然后把新 frame 压栈（first=true，首个元素前不输出逗号）。
 * 已 done 或超过 JSON_OUT_MAX_DEPTH 时按参数错误拒绝。
 */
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

/*
 * 容器闭合：栈顶类型必须匹配；对象还要求没有“键已写、值未写”的挂起键，
 * 否则会产出 "{"a":}" 这类非法 JSON。闭合后视为一个完整值。
 */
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

/* 开始一个对象容器。 */
int json_out_object_begin(json_out_t *s)
{
    return out_begin(s, OUT_OBJ, '{');
}

/* 开始一个数组容器。 */
int json_out_array_begin(json_out_t *s)
{
    return out_begin(s, OUT_ARR, '[');
}

/* 闭合对象；挂起键未赋值会报错，防止输出非法结构。 */
int json_out_object_end(json_out_t *s)
{
    return out_end(s, OUT_OBJ, '}', true);
}

/* 闭合数组。 */
int json_out_array_end(json_out_t *s)
{
    return out_end(s, OUT_ARR, ']', false);
}

/*
 * 写对象键：自动处理前置逗号，输出 "key": 并把 key_pending 置位。
 * 仅允许在对象帧内、且当前没有挂起键时调用；随后必须紧跟一个值，
 * 否则 out_end/set_key 会因挂起键报错。
 */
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

/* 输出 NUL 结尾字符串值（长度由 strlen 决定）。 */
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

/*
 * 输出定长字符数组：最多读取 cap-1 字节，遇 '\0' 提前停止。
 * 与 out_string_cap 一致，避免定长字段把数组尾部未初始化字节写出。
 */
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

/* 输出指定长度的字符串（可含内嵌 '\0'，按给定 len 精确转义写出）。 */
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

/* 输出浮点数；NaN/Inf/超出定点范围时由 out_double 降级为 null。 */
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

/* 输出有符号 64 位整数。 */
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

/* 输出无符号 64 位整数。 */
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

/* 输出布尔字面量 true/false。 */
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

/* 输出 null 字面量。 */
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
