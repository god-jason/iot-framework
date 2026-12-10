/*
 * strconv.c - 字符串与标量互转实现
 */

#include "strconv.h"

#include "strings.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ============================== 字符串 -> 值 ============================== */

/* 严格检查起始字符：允许可选符号后必须紧跟数字 */
static bool text_head_ok(const char *s, bool allow_neg)
{
    if (s == NULL || s[0] == '\0') {
        return false;
    }
    if (s[0] == '+') {
        s++;
    } else if (s[0] == '-') {
        if (!allow_neg) {
            return false;
        }
        s++;
    }
    return (s[0] >= '0' && s[0] <= '9');
}

/* 十进制浮点解析结果：尾数 + 十进制指数 */
typedef struct {
    uint64_t mant;
    uint32_t sig;
    int32_t  exp10;
    bool     neg;
} fp_parts_t;

/*
 * 解析浮点语法（不含指数范围校验）：
 *   可选符号、整数/小数（至少一位数字）、可选 e/E 指数。
 * maxsig 限制累计的有效数字位数（float 9、double 17）。
 */
static bool parse_parts(const char *s, uint32_t maxsig, fp_parts_t *p)
{
    const char *q;
    bool digits = false;

    if (s == NULL || s[0] == '\0' || p == NULL) {
        return false;
    }
    p->mant = 0U;
    p->sig = 0U;
    p->exp10 = 0;
    p->neg = false;

    q = s;
    if (*q == '+' || *q == '-') {
        p->neg = (*q == '-');
        q++;
    }
    /* 整数部分：前导 0 不计入有效位；超出 maxsig 的整数位补偿到指数 */
    while (*q >= '0' && *q <= '9') {
        digits = true;
        if (p->sig < maxsig) {
            if (p->sig > 0U || *q != '0') {
                p->mant = p->mant * 10U + (uint64_t)(*q - '0');
                p->sig++;
            }
        } else {
            p->exp10++;
        }
        q++;
    }
    if (*q == '.') {
        q++;
        /* 小数位全部计入指数；仅累计前 maxsig 位有效数字 */
        while (*q >= '0' && *q <= '9') {
            digits = true;
            if (p->sig < maxsig) {
                if (p->sig > 0U || *q != '0') {
                    p->mant = p->mant * 10U + (uint64_t)(*q - '0');
                    p->sig++;
                }
                p->exp10--;
            }
            q++;
        }
    }
    if (!digits) {
        return false;
    }
    if (*q == 'e' || *q == 'E') {
        const char *r = q + 1;
        int32_t e = 0;
        bool eneg = false;

        if (*r == '+' || *r == '-') {
            eneg = (*r == '-');
            r++;
        }
        if (*r < '0' || *r > '9') {
            return false;
        }
        while (*r >= '0' && *r <= '9') {
            if (e < 1000) {
                e = e * 10 + (*r - '0');
            }
            r++;
        }
        p->exp10 += eneg ? -e : e;
        q = r;
    }
    return (*q == '\0');
}

bool strconv_to_bool(const char *s, bool *out)
{
    if (s == NULL || out == NULL) {
        return false;
    }
    if (str_icmp(s, "1") || str_icmp(s, "on") || str_icmp(s, "true") ||
        str_icmp(s, "yes")) {
        *out = true;
        return true;
    }
    if (str_icmp(s, "0") || str_icmp(s, "off") || str_icmp(s, "false") ||
        str_icmp(s, "no")) {
        *out = false;
        return true;
    }
    return false;
}

bool strconv_to_int(const char *s, int32_t *out)
{
    char *end = NULL;
    long v;

    if (out == NULL || !text_head_ok(s, true)) {
        return false;
    }
    errno = 0;
    v = strtol(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    if (errno == ERANGE || v > (long)INT32_MAX || v < (long)INT32_MIN) {
        return false;
    }
    *out = (int32_t)v;
    return true;
}

bool strconv_to_uint(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (out == NULL || !text_head_ok(s, false)) {
        return false;
    }
    errno = 0;
    v = strtoul(s, &end, 10);
    if (end == s || *end != '\0') {
        return false;
    }
    if (errno == ERANGE || v > (unsigned long)UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

bool strconv_to_int64(const char *s, int64_t *out)
{
    char *end = NULL;
    long long v;

    if (out == NULL || !text_head_ok(s, true)) {
        return false;
    }
    errno = 0;
    v = strtoll(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE) {
        return false;
    }
    *out = (int64_t)v;
    return true;
}

bool strconv_to_uint64(const char *s, uint64_t *out)
{
    char *end = NULL;
    unsigned long long v;

    if (out == NULL || !text_head_ok(s, false)) {
        return false;
    }
    errno = 0;
    v = strtoull(s, &end, 10);
    if (end == s || *end != '\0' || errno == ERANGE) {
        return false;
    }
    *out = (uint64_t)v;
    return true;
}

bool strconv_to_float(const char *s, float *out)
{
    fp_parts_t p;
    float v;

    if (out == NULL || !parse_parts(s, 9U, &p)) {
        return false;
    }
    if (p.mant == 0U) {
        *out = p.neg ? -0.0f : 0.0f;
        return true;
    }
    /* 数量级明显越界时提前失败，避免长循环 */
    if (p.exp10 > 40 || p.exp10 < -50) {
        return false;
    }
    v = (float)p.mant;
    while (p.exp10 > 0) {
        v *= 10.0f;
        p.exp10--;
    }
    while (p.exp10 < 0) {
        v *= 0.1f;
        p.exp10++;
    }
    if (v > FLT_MAX) {
        return false;
    }
    /* 下溢到 0 是合法的极小值（如 1e-45），不是语法错误 */
    *out = p.neg ? -v : v;
    return true;
}

bool strconv_to_double(const char *s, double *out)
{
    fp_parts_t p;
    double v;

    if (out == NULL || !parse_parts(s, 17U, &p)) {
        return false;
    }
    if (p.mant == 0U) {
        *out = p.neg ? -0.0 : 0.0;
        return true;
    }
    if (p.exp10 > 350 || p.exp10 < -350) {
        return false;
    }
    v = (double)p.mant;
    while (p.exp10 > 0) {
        v *= 10.0;
        p.exp10--;
    }
    while (p.exp10 < 0) {
        v *= 0.1;
        p.exp10++;
    }
    if (v > DBL_MAX) {
        return false;
    }
    *out = p.neg ? -v : v;
    return true;
}

bool strconv_parse_int64(const char *s, bool *neg, uint64_t *mag)
{
    const char *p = s;
    const char *end;
    uint64_t v = 0U;
    bool minus = false;

    if (s == NULL || neg == NULL || mag == NULL) {
        return false;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    end = p + strlen(p);
    while (end > p &&
           (end[-1] == ' ' || end[-1] == '\t' ||
            end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }
    if (p >= end) {
        return false;
    }

    /* 寄存器类型前缀只表示类型，这里忽略 */
    if (*p == 'H' || *p == 'h' || *p == 'I' || *p == 'i' ||
        *p == 'C' || *p == 'c' || *p == 'D' || *p == 'd') {
        p++;
        if (p >= end) {
            return false;
        }
    }
    if (*p == '-' || *p == '+') {
        minus = (*p == '-');
        p++;
        if (p >= end) {
            return false;
        }
    }
    if ((end - p) >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        if (minus) {
            return false;               /* 十六进制不接受符号 */
        }
        p += 2;
        if (p >= end) {
            return false;
        }
        while (p < end) {
            char c = *p++;
            uint32_t d;

            if (c >= '0' && c <= '9') {
                d = (uint32_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (uint32_t)(c - 'a') + 10U;
            } else if (c >= 'A' && c <= 'F') {
                d = (uint32_t)(c - 'A') + 10U;
            } else {
                return false;
            }
            /* 等价于 (UINT64_MAX - d) / 16：d <= 15 时上界恒为 2^60-1 */
            if (v > (UINT64_MAX >> 4)) {
                return false;
            }
            v = (v << 4) + d;
        }
    } else {
        while (p < end) {
            uint32_t d;

            if (*p < '0' || *p > '9') {
                return false;
            }
            d = (uint32_t)(*p++ - '0');
            /* 常量除法在编译期求值，避免 64 位除法辅助函数 */
            if (v > (UINT64_MAX / 10U) ||
                (v == (UINT64_MAX / 10U) && d > (UINT64_MAX % 10U))) {
                return false;
            }
            v = v * 10U + d;
        }
    }
    *neg = minus;
    *mag = v;
    return true;
}

/* ============================== 值 -> 字符串 ============================== */

/* 无符号 64 位 -> buf（至少 21 字节），返回字符数 */
static uint32_t u64_text(uint64_t v, char *buf)
{
    int n;

    if (v < 1000000000ULL) {
        n = str_printf(buf, 21U, "%lu", (unsigned long)v);
    } else if (v < 1000000000000000000ULL) {
        n = str_printf(buf, 21U, "%lu%09lu",
                       (unsigned long)(v / 1000000000ULL),
                       (unsigned long)(v % 1000000000ULL));
    } else {
        n = str_printf(buf, 21U, "%lu%09lu%09lu",
                       (unsigned long)(v / 1000000000000000000ULL),
                       (unsigned long)((v / 1000000000ULL) % 1000000000ULL),
                       (unsigned long)(v % 1000000000ULL));
    }
    return (n > 0) ? (uint32_t)n : 0U;
}

/* 把 text[0..n) 复制到 buf 并以 '\0' 结尾；空间不足返回 -1 */
static int put_text(char *buf, uint32_t cap, const char *text, uint32_t n)
{
    if (buf == NULL || cap <= n) {
        return -1;
    }
    memcpy(buf, text, n);
    buf[n] = '\0';
    return (int)n;
}

int strconv_from_bool(char *buf, uint32_t cap, bool v)
{
    const char *text = v ? "true" : "false";

    return put_text(buf, cap, text, (uint32_t)strlen(text));
}

int strconv_from_int(char *buf, uint32_t cap, int v)
{
    return strconv_from_int64(buf, cap, (int64_t)v);
}

int strconv_from_uint(char *buf, uint32_t cap, unsigned int v)
{
    return strconv_from_uint64(buf, cap, (uint64_t)v);
}

int strconv_from_int64(char *buf, uint32_t cap, int64_t v)
{
    char tmp[22];
    uint32_t p = 0U;
    uint64_t mag;

    if (buf == NULL) {
        return -1;
    }
    if (v < 0) {
        tmp[p++] = '-';
        mag = (uint64_t)(-(v + 1)) + 1ULL;
    } else {
        mag = (uint64_t)v;
    }
    p += u64_text(mag, &tmp[p]);
    return put_text(buf, cap, tmp, p);
}

int strconv_from_uint64(char *buf, uint32_t cap, uint64_t v)
{
    char tmp[21];

    if (buf == NULL) {
        return -1;
    }
    return put_text(buf, cap, tmp, u64_text(v, tmp));
}

int strconv_from_float(char *buf, uint32_t cap, float v)
{
    return strconv_from_double(buf, cap, (double)v);
}

int strconv_from_double(char *buf, uint32_t cap, double v)
{
    char tmp[40];
    char frac[6];
    uint32_t p = 0U;
    uint64_t ip;
    uint32_t fp;
    bool neg;
    double a;
    int i;
    int last = 5;

    if (buf == NULL || cap == 0U) {
        return -1;
    }
    /* 定点最多 6 位小数；非有限值或 |v| >= 1e19 视为不可表示 */
    if (!isfinite(v) || v >= 1.0e19 || v <= -1.0e19) {
        return -1;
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
    p += u64_text(ip, &tmp[p]);
    if (last >= 0) {
        tmp[p++] = '.';
        for (i = 0; i <= last; i++) {
            tmp[p++] = frac[i];
        }
    }
    return put_text(buf, cap, tmp, p);
}
