/*
 * strconv.c - 数值/进制转换的 libc 实现（strto 系列 / ato 系列 / itoa / utoa）
 */

#include "strconv.h"

#include "strings.h"

#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <string.h>

/* ============================== 内部解析 ============================== */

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
 * 成功时 *end 指向第一个未消费字符；指数缺少数字时停在 'e' 前。
 */
static bool parse_parts(const char *s, uint32_t maxsig, fp_parts_t *p,
                        const char **end)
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
        if (*r >= '0' && *r <= '9') {
            while (*r >= '0' && *r <= '9') {
                if (e < 1000) {
                    e = e * 10 + (*r - '0');
                }
                r++;
            }
            p->exp10 += eneg ? -e : e;
            q = r;
        }
    }
    if (end != NULL) {
        *end = q;
    }
    return true;
}

/* 跳过 strtol 语义允许的前导空白 */
static const char *scan_skip_ws(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    return p;
}

/* 字符 -> 数字值（0..35）；非法返回 -1 */
static int digit_val(char c)
{
    if (c >= '0' && c <= '9') {
        return (int)(c - '0');
    }
    if (c >= 'a' && c <= 'z') {
        return (int)(c - 'a') + 10;
    }
    if (c >= 'A' && c <= 'Z') {
        return (int)(c - 'A') + 10;
    }
    return -1;
}

/*
 * 解析无符号幅度（不处理符号、不跳过空白）。
 * base：0（自动识别 0x/0 前缀）、2..36。
 * 成功返回 true 并写 *out、*end；无数字或溢出返回 false。
 * 溢出判断使用 64 位除法；工程内已链接 __udivmoddi4，不额外增加依赖。
 */
static bool parse_u64_prefix(const char *s, const char **end, uint32_t base,
                             uint64_t *out)
{
    const char *p = s;
    uint64_t v = 0U;
    bool any = false;

    if (s == NULL || out == NULL) {
        return false;
    }
    if (base == 0U) {
        if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            base = 16U;
            p += 2;
        } else if (p[0] == '0') {
            base = 8U;
        } else {
            base = 10U;
        }
    } else if (base == 16U && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        p += 2;
    }
    if (base < 2U || base > 36U) {
        return false;
    }

    for (;;) {
        int d = digit_val(*p);

        if (d < 0 || (uint32_t)d >= base) {
            break;
        }
        if (v > (UINT64_MAX - (uint64_t)d) / base) {
            return false;
        }
        v = v * base + (uint64_t)d;
        any = true;
        p++;
    }
    if (!any) {
        return false;
    }
    *out = v;
    if (end != NULL) {
        *end = p;
    }
    return true;
}

/* ============================== libc 兼容接口 ============================== */

/* 不区分大小写匹配字面前缀；成功返回后缀起点，失败返回 NULL */
static const char *match_ci(const char *s, const char *lit)
{
    while (*lit != '\0') {
        if (libc_lower_char(*s) != *lit) {
            return NULL;
        }
        s++;
        lit++;
    }
    return s;
}

static bool base_valid(int base)
{
    return (base == 0 || (base >= 2 && base <= 36));
}

long libc_strtol(const char *nptr, char **endptr, int base)
{
    const char *p;
    const char *e = NULL;
    uint64_t mag;
    bool neg = false;
    long v;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0;
    }
    if (!base_valid(base)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        errno = EINVAL;
        return 0;
    }
    p = scan_skip_ws(nptr);
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (!parse_u64_prefix(p, &e, (uint32_t)base, &mag)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0;
    }
    if (neg) {
        if (mag > (uint64_t)LONG_MAX + 1U) {
            errno = ERANGE;
            v = LONG_MIN;
        } else if (mag == (uint64_t)LONG_MAX + 1U) {
            v = LONG_MIN;
        } else {
            v = -(long)mag;
        }
    } else if (mag > (uint64_t)LONG_MAX) {
        errno = ERANGE;
        v = LONG_MAX;
    } else {
        v = (long)mag;
    }
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    return v;
}

unsigned long libc_strtoul(const char *nptr, char **endptr, int base)
{
    const char *p;
    const char *e = NULL;
    uint64_t mag;
    bool neg = false;
    unsigned long v;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0U;
    }
    if (!base_valid(base)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        errno = EINVAL;
        return 0U;
    }
    p = scan_skip_ws(nptr);
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (!parse_u64_prefix(p, &e, (uint32_t)base, &mag)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0U;
    }
    if (neg) {
        if (sizeof(unsigned long) < sizeof(uint64_t) &&
            mag > (uint64_t)ULONG_MAX + 1U) {
            errno = ERANGE;
            v = ULONG_MAX;
        } else {
            v = (unsigned long)(0U - mag);
        }
    } else if (mag > (uint64_t)ULONG_MAX) {
        errno = ERANGE;
        v = ULONG_MAX;
    } else {
        v = (unsigned long)mag;
    }
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    return v;
}

long long libc_strtoll(const char *nptr, char **endptr, int base)
{
    const char *p;
    const char *e = NULL;
    uint64_t mag;
    bool neg = false;
    long long v;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0;
    }
    if (!base_valid(base)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        errno = EINVAL;
        return 0;
    }
    p = scan_skip_ws(nptr);
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (!parse_u64_prefix(p, &e, (uint32_t)base, &mag)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0;
    }
    if (neg) {
        if (mag > (uint64_t)LLONG_MAX + 1U) {
            errno = ERANGE;
            v = LLONG_MIN;
        } else if (mag == (uint64_t)LLONG_MAX + 1U) {
            v = LLONG_MIN;
        } else {
            v = -(long long)mag;
        }
    } else if (mag > (uint64_t)LLONG_MAX) {
        errno = ERANGE;
        v = LLONG_MAX;
    } else {
        v = (long long)mag;
    }
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    return v;
}

unsigned long long libc_strtoull(const char *nptr, char **endptr, int base)
{
    const char *p;
    const char *e = NULL;
    uint64_t mag;
    bool neg = false;
    unsigned long long v;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0U;
    }
    if (!base_valid(base)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        errno = EINVAL;
        return 0U;
    }
    p = scan_skip_ws(nptr);
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if (!parse_u64_prefix(p, &e, (uint32_t)base, &mag)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0U;
    }
    v = neg ? (unsigned long long)(0U - mag) : (unsigned long long)mag;
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    return v;
}

double libc_strtod(const char *nptr, char **endptr)
{
    const char *p;
    const char *q;
    const char *e = NULL;
    const char *r;
    fp_parts_t fp;
    double v;
    int sign = 1;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0.0;
    }
    p = scan_skip_ws(nptr);
    q = p;
    if (*q == '+' || *q == '-') {
        sign = (*q == '-') ? -1 : 1;
        q++;
    }
    r = match_ci(q, "infinity");
    if (r == NULL) {
        r = match_ci(q, "inf");
    }
    if (r != NULL) {
        if (endptr != NULL) {
            *endptr = (char *)r;
        }
        return (sign < 0) ? -INFINITY : INFINITY;
    }
    r = match_ci(q, "nan");
    if (r != NULL) {
        e = r;
        if (*e == '(') {
            const char *z = strchr(e + 1, ')');

            if (z != NULL) {
                e = z + 1;
            }
        }
        if (endptr != NULL) {
            *endptr = (char *)e;
        }
        return NAN;
    }
    if (!parse_parts(p, 17U, &fp, &e)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0.0;
    }
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    if (fp.mant == 0U) {
        return fp.neg ? -0.0 : 0.0;
    }
    if (fp.exp10 > 350 || fp.exp10 < -350) {
        errno = ERANGE;
        return fp.neg ? -HUGE_VAL : HUGE_VAL;
    }
    v = (double)fp.mant;
    while (fp.exp10 > 0) {
        v *= 10.0;
        fp.exp10--;
    }
    while (fp.exp10 < 0) {
        v *= 0.1;
        fp.exp10++;
    }
    if (v > DBL_MAX) {
        errno = ERANGE;
        return fp.neg ? -HUGE_VAL : HUGE_VAL;
    }
    return fp.neg ? -v : v;
}

float libc_strtof(const char *nptr, char **endptr)
{
    const char *p;
    const char *q;
    const char *e = NULL;
    const char *r;
    fp_parts_t fp;
    float v;
    int sign = 1;

    if (nptr == NULL) {
        if (endptr != NULL) {
            *endptr = NULL;
        }
        return 0.0f;
    }
    p = scan_skip_ws(nptr);
    q = p;
    if (*q == '+' || *q == '-') {
        sign = (*q == '-') ? -1 : 1;
        q++;
    }
    r = match_ci(q, "infinity");
    if (r == NULL) {
        r = match_ci(q, "inf");
    }
    if (r != NULL) {
        if (endptr != NULL) {
            *endptr = (char *)r;
        }
        return (sign < 0) ? -INFINITY : INFINITY;
    }
    r = match_ci(q, "nan");
    if (r != NULL) {
        e = r;
        if (*e == '(') {
            const char *z = strchr(e + 1, ')');

            if (z != NULL) {
                e = z + 1;
            }
        }
        if (endptr != NULL) {
            *endptr = (char *)e;
        }
        return NAN;
    }
    if (!parse_parts(p, 9U, &fp, &e)) {
        if (endptr != NULL) {
            *endptr = (char *)nptr;
        }
        return 0.0f;
    }
    if (endptr != NULL) {
        *endptr = (char *)e;
    }
    if (fp.mant == 0U) {
        return fp.neg ? -0.0f : 0.0f;
    }
    if (fp.exp10 > 40 || fp.exp10 < -50) {
        errno = ERANGE;
        return fp.neg ? -HUGE_VALF : HUGE_VALF;
    }
    v = (float)fp.mant;
    while (fp.exp10 > 0) {
        v *= 10.0f;
        fp.exp10--;
    }
    while (fp.exp10 < 0) {
        v *= 0.1f;
        fp.exp10++;
    }
    if (v > FLT_MAX) {
        errno = ERANGE;
        return fp.neg ? -HUGE_VALF : HUGE_VALF;
    }
    return fp.neg ? -v : v;
}

int libc_atoi(const char *nptr)
{
    return (int)libc_strtol(nptr, NULL, 10);
}

long libc_atol(const char *nptr)
{
    return libc_strtol(nptr, NULL, 10);
}

long long libc_atoll(const char *nptr)
{
    return libc_strtoll(nptr, NULL, 10);
}

double libc_atof(const char *nptr)
{
    return libc_strtod(nptr, NULL);
}

/* 无符号 64 位 -> 指定进制文本，返回字符数并补 '\0' */
static uint32_t u64_base_text(uint64_t v, char *buf, uint32_t base)
{
    static const char digits[] = "0123456789abcdefghijklmnopqrstuvwxyz";
    char tmp[65];
    uint32_t n = 0U;
    uint32_t i;

    do {
        tmp[n++] = digits[v % base];
        v /= base;
    } while (v != 0U);
    for (i = 0U; i < n; i++) {
        buf[i] = tmp[n - 1U - i];
    }
    buf[n] = '\0';
    return n;
}

char *libc_itoa(int value, char *str, int base)
{
    if (str == NULL) {
        return NULL;
    }
    if (base < 2 || base > 36) {
        str[0] = '\0';
        return str;
    }
    if (base == 10 && value < 0) {
        str[0] = '-';
        (void)u64_base_text((uint64_t)(-(value + 1)) + 1U,
                            str + 1, (uint32_t)base);
    } else {
        (void)u64_base_text((uint32_t)value, str, (uint32_t)base);
    }
    return str;
}

char *libc_utoa(unsigned int value, char *str, int base)
{
    if (str == NULL) {
        return NULL;
    }
    if (base < 2 || base > 36) {
        str[0] = '\0';
        return str;
    }
    (void)u64_base_text((uint64_t)value, str, (uint32_t)base);
    return str;
}
