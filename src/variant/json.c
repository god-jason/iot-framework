/*
 * json.c - JSON 基础原语实现（输出缓冲与转义）
 */

#include "json.h"

#include "ros_mem.h"
#include "strings.h"

#include <math.h>
#include <string.h>

/* ============================== 序列化 ============================== */

/*
 * 确保在已写入内容之外还能再追加 extra 字节（另加结尾 '\0'）。
 * 容量不足时从 64 字节起按 2 倍增长；成功返回 true，内存不足返回 false。
 */
static bool json_out_reserve(json_out_t *o, uint32_t extra)
{
    uint32_t need = o->len + extra + 1U;    /* +1 留给结尾 '\0' */
    uint32_t cap;
    char *p;

    if (need <= o->cap) {
        return true;
    }
    cap = (o->cap == 0U) ? 64U : o->cap;
    while (cap < need) {
        if (cap > 0x7FFFFFFFU) {
            return false;
        }
        cap *= 2U;
    }
    p = (char *)ros_mem_realloc(o->buf, cap);
    if (p == NULL) {
        return false;
    }
    o->buf = p;
    o->cap = cap;
    return true;
}

/* 追加 n 字节原始数据（不做任何转义），并维护结尾 '\0' */
bool json_out_put(json_out_t *o, const char *s, uint32_t n)
{
    if (!json_out_reserve(o, n)) {
        return false;
    }
    memcpy(o->buf + o->len, s, n);
    o->len += n;
    o->buf[o->len] = '\0';
    return true;
}

/* 追加单个字符 */
bool json_out_putc(json_out_t *o, char c)
{
    return json_out_put(o, &c, 1U);
}

/* 追加以 '\0' 结尾的字符串（strlen 计长） */
bool json_out_puts(json_out_t *o, const char *s)
{
    return json_out_put(o, s, (uint32_t)strlen(s));
}

/* 写 JSON 字符串：加引号，转义 " 与 \，控制字符 <0x20 用 \u00XX */
bool json_out_put_string(json_out_t *o, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    char esc[6];
    const unsigned char *p = (const unsigned char *)s;

    if (!json_out_putc(o, '"')) {
        return false;
    }
    for (; *p != 0U; p++) {
        unsigned char c = *p;

        switch (c) {
        case '"':  if (!json_out_put(o, "\\\"", 2U)) return false; break;
        case '\\': if (!json_out_put(o, "\\\\", 2U)) return false; break;
        case '\b': if (!json_out_put(o, "\\b", 2U)) return false; break;
        case '\f': if (!json_out_put(o, "\\f", 2U)) return false; break;
        case '\n': if (!json_out_put(o, "\\n", 2U)) return false; break;
        case '\r': if (!json_out_put(o, "\\r", 2U)) return false; break;
        case '\t': if (!json_out_put(o, "\\t", 2U)) return false; break;
        default:
            if (c < 0x20U) {
                esc[0] = '\\';
                esc[1] = 'u';
                esc[2] = '0';
                esc[3] = '0';
                esc[4] = hex[(c >> 4) & 0x0FU];
                esc[5] = hex[c & 0x0FU];
                if (!json_out_put(o, esc, sizeof(esc))) return false;
            } else if (!json_out_putc(o, (char)c)) {
                return false;
            }
            break;
        }
    }
    return json_out_putc(o, '"');
}

/* 写 int64：手工十进制，避免依赖 libc 的 long long printf */
bool json_out_put_i64(json_out_t *o, int64_t v)
{
    char digits[21];
    char text[22];
    uint32_t n = 0U;
    uint32_t j = 0U;
    bool neg = (v < 0);
    uint64_t mag = neg ? (uint64_t)(-(v + 1)) + 1U : (uint64_t)v;

    if (mag == 0U) {
        return json_out_put(o, "0", 1U);
    }
    while (mag > 0U && n < sizeof(digits)) {
        digits[n++] = (char)('0' + (uint32_t)(mag % 10U));
        mag /= 10U;
    }
    if (neg) {
        text[j++] = '-';
    }
    while (n > 0U) {
        text[j++] = digits[--n];
    }
    return json_out_put(o, text, j);
}

/* 写 uint64：手工十进制，避免依赖 libc 的 long long printf */
bool json_out_put_u64(json_out_t *o, uint64_t v)
{
    char digits[21];
    char text[21];
    uint32_t n = 0U;
    uint32_t j = 0U;

    if (v == 0U) {
        return json_out_put(o, "0", 1U);
    }
    while (v > 0U && n < sizeof(digits)) {
        digits[n++] = (char)('0' + (uint32_t)(v % 10U));
        v /= 10U;
    }
    while (n > 0U) {
        text[j++] = digits[--n];
    }
    return json_out_put(o, text, j);
}

/*
 * 写浮点：NaN/Inf 不是合法 JSON 数字，统一输出 null。
 * digits 为有效数字位数（float32 取 7，float64 取 15）。
 * 不依赖 libc 浮点 printf，自行归一化并拼装十进制/科学计数法。
 */
bool json_out_put_double(json_out_t *o, double v, uint32_t digits)
{
    char tmp[48];
    char rev[16];                   /* 逆序的十进制数字 */
    uint32_t nr = 0U;
    uint32_t start = 0U;
    uint32_t n;
    uint32_t i;
    uint32_t p = 0U;
    int32_t exp10 = 0;
    bool neg = (v < 0.0);
    double a = neg ? -v : v;
    uint64_t scale = 1U;
    uint64_t m;

    if (!isfinite(v)) {
        return json_out_put(o, "null", 4U);      /* NaN/Inf 不是合法 JSON 数字 */
    }
    if (a == 0.0) {
        return json_out_put(o, "0", 1U);
    }
    /* 归一化到 [1,10)，同时累计十进制指数 */
    while (a >= 10.0) {
        a *= 0.1;
        exp10++;
    }
    while (a < 1.0) {
        a *= 10.0;
        exp10--;
    }
    for (i = 1U; i < digits; i++) {
        scale *= 10U;
    }
    /* 取 digits 位有效数字并四舍五入；进位到 10^digits 时回退一位 */
    m = (uint64_t)(a * (double)scale + 0.5);
    if (m >= scale * 10U) {
        m /= 10U;
        exp10++;
    }
    /* 拆分数字（逆序）并去掉尾随 0，至少保留 1 位 */
    while (m > 0U) {
        rev[nr++] = (char)('0' + (m % 10U));
        m /= 10U;
    }
    while (start + 1U < nr && rev[start] == '0') {
        start++;
    }
    n = nr - start;

    if (neg) {
        tmp[p++] = '-';
    }
    if (exp10 < -4 || exp10 >= (int32_t)digits) {
        /* 科学计数法：d[.ddd]e[-]X */
        tmp[p++] = rev[nr - 1U];
        if (n > 1U) {
            tmp[p++] = '.';
            for (i = 1U; i < n; i++) {
                tmp[p++] = rev[nr - 1U - i];
            }
        }
        p += (uint32_t)str_printf(&tmp[p], (uint32_t)(sizeof(tmp) - p),
                                  "e%d", (int)exp10);
    } else if (exp10 >= 0) {
        uint32_t ip = (uint32_t)exp10 + 1U;     /* 小数点前的位数 */

        if (n <= ip) {
            for (i = 0U; i < n; i++) {
                tmp[p++] = rev[nr - 1U - i];
            }
            for (i = n; i < ip; i++) {
                tmp[p++] = '0';
            }
        } else {
            for (i = 0U; i < ip; i++) {
                tmp[p++] = rev[nr - 1U - i];
            }
            tmp[p++] = '.';
            for (i = ip; i < n; i++) {
                tmp[p++] = rev[nr - 1U - i];
            }
        }
    } else {
        /* 0.000ddd */
        tmp[p++] = '0';
        tmp[p++] = '.';
        for (i = 0U; i < (uint32_t)(-exp10 - 1); i++) {
            tmp[p++] = '0';
        }
        for (i = 0U; i < n; i++) {
            tmp[p++] = rev[nr - 1U - i];
        }
    }
    tmp[p] = '\0';
    return json_out_put(o, tmp, p);
}
