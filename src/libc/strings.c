/*
 * strings.c - 通用字符串处理实现
 */

#include "strings.h"
#include "ros.h"
#include "common.h"

#include <stdint.h>

/* ---------------- 判断 / 拷贝 / 编辑 ---------------- */

/*
 * 大小写不敏感比较（仅折叠 ASCII A-Z）。
 * NULL 安全：两者都为 NULL 返回 0，仅一个为 NULL 返回非 0。
 * 返回 0 表示相等；非 0 表示不等（不保证三向字典序差值）。
 */
int libc_strcasecmp(const char *a, const char *b)
{
    if (a == NULL || b == NULL) {
        return (a == b) ? 0 : 1;
    }
    while (*a != '\0' && *b != '\0') {
        char ca = str_lower_char(*a);
        char cb = str_lower_char(*b);

        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        a++;
        b++;
    }
    return (int)str_lower_char(*a) - (int)str_lower_char(*b);
}

/* 大小写不敏感比较前 n 个字符；遇到任一字符串的 '\0' 即停止。 */
int libc_strncasecmp(const char *a, const char *b, uint32_t n)
{
    uint32_t i;

    if (a == NULL || b == NULL) {
        return (a == b) ? 0 : 1;
    }
    for (i = 0U; i < n; i++) {
        char ca = str_lower_char(a[i]);
        char cb = str_lower_char(b[i]);

        if (ca != cb) {
            return (int)ca - (int)cb;
        }
        if (a[i] == '\0') {
            return 0;
        }
    }
    return 0;
}

/*
 * 判断 s 是否以 prefix 开头（大小写敏感）。
 * 任一参数为 NULL 返回 false；先取 prefix 长度再 strncmp，s 较短时由
 * strncmp 在 '\0' 处停止，不会越界读取。
 */
bool str_starts_with(const char *s, const char *prefix)
{
    size_t n;

    if (s == NULL || prefix == NULL) {
        return false;
    }
    n = strlen(prefix);
    return strncmp(s, prefix, n) == 0;
}

/* ---------------- 拷贝 / 编辑 ---------------- */

/*
 * 安全拷贝字符串（等价 BSD strlcpy）：最多写 size-1 字节并补 '\0'。
 * 返回 strlen(src)（可能大于 size-1，用于判断截断）；src 为 NULL 按空串处理。
 */
size_t libc_strlcpy(char *dst, const char *src, size_t size)
{
    size_t n = 0U;

    if (src == NULL) {
        src = "";
    }
    while (src[n] != '\0') {
        n++;
    }
    if (dst != NULL && size > 0U) {
        size_t c = (n < size) ? n : (size - 1U);

        memcpy(dst, src, c);
        dst[c] = '\0';
    }
    return n;
}

/*
 * 复制 NUL 结尾字符串到堆（malloc）。
 * 返回新副本，调用方必须用 free 释放；s 为 NULL 或内存不足返回 NULL。
 * 分配失败不会留下中间内存。
 */
char *libc_strdup(const char *s)
{
    size_t len;
    char *p;

    if (s == NULL) {
        return NULL;
    }
    len = strlen(s);
    p = (char *)malloc(len + 1U);
    if (p == NULL) {
        return NULL;
    }
    memcpy(p, s, len + 1U);
    return p;
}

/*
 * 原地去掉首尾空白（空格/\t/\r/\n），返回处理后长度。
 * 只有存在前导空白时才用 memmove 左移剩余内容，避免无谓搬移；
 * 不分配内存，s 为 NULL 时返回 0。
 */
uint32_t str_trim(char *s)
{
    uint32_t len;
    uint32_t begin = 0U;

    if (s == NULL) {
        return 0U;
    }
    len = (uint32_t)strlen(s);
    while (begin < len &&
           (s[begin] == ' ' || s[begin] == '\t' ||
            s[begin] == '\r' || s[begin] == '\n')) {
        begin++;
    }
    while (len > begin &&
           (s[len - 1U] == ' ' || s[len - 1U] == '\t' ||
            s[len - 1U] == '\r' || s[len - 1U] == '\n')) {
        len--;
    }
    if (begin != 0U) {
        memmove(s, &s[begin], len - begin);
    }
    s[len - begin] = '\0';
    return len - begin;
}

/* ---------------- 格式化输出 ---------------- */

/*
 * 格式化输出上下文：buf/cap 为调用方缓冲，pos 为已尝试写入的位置，
 * total 为按 C99 语义本应写入的总长度（可能大于 cap）。
 * pos 始终递增，是否真正写入 buf 由 str_fmt_putc 判断。
 */
typedef struct {
    char    *buf;
    uint32_t cap;
    uint32_t pos;       /* 已尝试写入的字符数 */
    int      total;     /* 本应写入的总长度（C99 返回值） */
} str_fmt_t;

/*
 * 写入一个字符并累计计数。
 * 始终为结尾 '\0' 预留 1 字节（pos+1 < cap 才落盘），因此不会越界；
 * 超出容量的部分只增加 total，用于返回“本应写入的长度”。
 * buf 为 NULL 时仅计数；cap 由调用方保证与 buf 匹配。
 */
static void str_fmt_putc(str_fmt_t *f, char c)
{
    if (f->buf != NULL && f->pos + 1U < f->cap) {
        f->buf[f->pos] = c;
    }
    f->pos++;
    f->total++;
}

/* 重复写入 n 个字符 c，用于空格/零填充；无返回值。 */
static void str_fmt_pad(str_fmt_t *f, char c, uint32_t n)
{
    while (n > 0U) {
        str_fmt_putc(f, c);
        n--;
    }
}

/* 十进制无符号转字符（逆序写入 tmp） */
/*
 * 逆序写入 tmp（不补 '\0'），返回位数；tmp 至少需 20 字节
 * （64 位 unsigned long 上限），v 为 0 时也输出一位 '0'。
 */
static uint32_t str_fmt_utoa10(char *tmp, unsigned long v)
{
    uint32_t n = 0U;

    do {
        tmp[n++] = (char)('0' + (char)(v % 10U));
        v /= 10U;
    } while (v != 0U);
    return n;
}

/* 十六进制无符号转字符（逆序写入 tmp） */
/*
 * upper 选择大写字母表；tmp 至少需 16 字节，v 为 0 时输出一位 '0'；
 * 返回位数，不写结尾 '\0'。
 */
static uint32_t str_fmt_utoa16(char *tmp, unsigned long v, bool upper)
{
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    uint32_t n = 0U;

    do {
        tmp[n++] = digits[v & 0x0FU];
        v >>= 4;
    } while (v != 0U);
    return n;
}

/*
 * 按宽度 / 精度 / 标志输出一个整数。
 * prefix 为 "0x" 等前缀（%p 用），neg 表示负数符号。
 */
/*
 * 其余参数：uv 为绝对值（负数已转为无符号）；hex/upper 选择进制与字母大小写；
 * left/zero 对应 '-'/'0' 标志；width 为最小宽度；prec 为最小位数（<0 未指定）。
 * 填充顺序：'0' 在符号/前缀之后补零，精度优先于 '0'；所有字符经
 * str_fmt_putc 输出，天然受缓冲容量约束。无返回值，tmp 为栈上逆序数字缓冲
 * （最长 64 位二进制 32 字节，足够十进制/十六进制使用）。
 */
static void str_fmt_number(str_fmt_t *f, unsigned long uv, bool hex, bool upper,
                           bool neg, bool left, bool zero,
                           uint32_t width, int32_t prec, const char *prefix)
{
    char tmp[32];
    uint32_t n = hex ? str_fmt_utoa16(tmp, uv, upper)
                     : str_fmt_utoa10(tmp, uv);
    uint32_t plen = 0U;
    uint32_t zeros = 0U;
    uint32_t len;
    uint32_t i;

    while (prefix != NULL && prefix[plen] != '\0') {
        plen++;
    }
    if (prec >= 0 && (uint32_t)prec > n) {
        zeros = (uint32_t)prec - n;             /* 精度：最小位数 */
    } else if (zero && prec < 0) {
        uint32_t base = plen + (neg ? 1U : 0U) + n;

        if (width > base) {
            zeros = width - base;               /* '0' 标志：补到宽度 */
        }
    }
    len = plen + (neg ? 1U : 0U) + zeros + n;
    if (!left && len < width) {
        str_fmt_pad(f, ' ', width - len);
    }
    if (neg) {
        str_fmt_putc(f, '-');
    }
    for (i = 0U; i < plen; i++) {
        str_fmt_putc(f, prefix[i]);
    }
    str_fmt_pad(f, '0', zeros);
    while (n > 0U) {
        str_fmt_putc(f, tmp[--n]);
    }
    if (left && len < width) {
        str_fmt_pad(f, ' ', width - len);
    }
}

/*
 * 精简 printf：支持 %s %c %d %i %u %x %X %p %% 与 '-'/'0' 标志、宽度（含 *）、
 * 精度（含 .*）、'l' 长度修饰；不支持浮点，未知转换按 "%<字符>" 原样输出。
 * 返回值同 C99：本应写入的字符数（不含 '\0'）；超长时截断但仍返回完整长度。
 * fmt 为 NULL，或 buf 为 NULL 且 cap>0 时返回 -1。
 * buf 非空且 cap>0 时总是以 '\0' 结尾；cap 为 0 时只计算长度、不写 buf。
 * 不分配内存；ap 由调用方 va_start/va_end 管理，本函数按格式消费。
 */
int libc_vsnprintf(char *buf, uint32_t cap, const char *fmt, va_list ap)
{
    str_fmt_t f;
    const char *p;

    f.buf = buf;
    f.cap = cap;
    f.pos = 0U;
    f.total = 0;
    if (buf != NULL && cap > 0U) {
        buf[0] = '\0';
    }
    if (fmt == NULL || (buf == NULL && cap > 0U)) {
        return -1;
    }

    p = fmt;
    while (*p != '\0') {
        bool left = false;
        bool zero = false;
        bool is_long = false;
        uint32_t width = 0U;
        int32_t prec = -1;
        char conv;

        if (*p != '%') {
            str_fmt_putc(&f, *p++);
            continue;
        }
        p++;

        /* 标志 */
        while (*p == '-' || *p == '0') {
            if (*p == '-') {
                left = true;
            } else {
                zero = true;
            }
            p++;
        }

        /* 宽度 */
        if (*p == '*') {
            int w = va_arg(ap, int);

            p++;
            if (w < 0) {
                left = true;
                w = -w;
            }
            width = (uint32_t)w;
        } else {
            while (*p >= '0' && *p <= '9') {
                width = width * 10U + (uint32_t)(*p - '0');
                p++;
            }
        }

        /* 精度 */
        if (*p == '.') {
            p++;
            if (*p == '*') {
                int v = va_arg(ap, int);

                p++;
                prec = (v >= 0) ? v : -1;
            } else {
                prec = 0;
                while (*p >= '0' && *p <= '9') {
                    prec = prec * 10 + (*p - '0');
                    p++;
                }
            }
        }

        /* 长度修饰（仅支持 long） */
        if (*p == 'l') {
            is_long = true;
            p++;
        }

        conv = *p;
        if (conv == '\0') {
            break;
        }
        p++;

        switch (conv) {
        case '%':
            str_fmt_putc(&f, '%');
            break;

        case 'c': {
            char ch = (char)va_arg(ap, int);

            if (!left && width > 1U) {
                str_fmt_pad(&f, ' ', width - 1U);
            }
            str_fmt_putc(&f, ch);
            if (left && width > 1U) {
                str_fmt_pad(&f, ' ', width - 1U);
            }
            break;
        }

        case 's': {
            const char *s = va_arg(ap, const char *);
            uint32_t n = 0U;
            uint32_t i;

            if (s == NULL) {
                s = "(null)";
            }
            while (s[n] != '\0' && (prec < 0 || n < (uint32_t)prec)) {
                n++;
            }
            if (!left && width > n) {
                str_fmt_pad(&f, ' ', width - n);
            }
            for (i = 0U; i < n; i++) {
                str_fmt_putc(&f, s[i]);
            }
            if (left && width > n) {
                str_fmt_pad(&f, ' ', width - n);
            }
            break;
        }

        case 'd':
        case 'i': {
            long v = is_long ? va_arg(ap, long) : (long)va_arg(ap, int);
            bool neg = (v < 0);
            unsigned long uv = neg ? ((unsigned long)(-(v + 1)) + 1UL)
                                   : (unsigned long)v;

            str_fmt_number(&f, uv, false, false, neg, left, zero,
                           width, prec, NULL);
            break;
        }

        case 'u': {
            unsigned long uv = is_long ? va_arg(ap, unsigned long)
                                       : (unsigned long)va_arg(ap, unsigned int);

            str_fmt_number(&f, uv, false, false, false, left, zero,
                           width, prec, NULL);
            break;
        }

        case 'x':
        case 'X': {
            unsigned long uv = is_long ? va_arg(ap, unsigned long)
                                       : (unsigned long)va_arg(ap, unsigned int);

            str_fmt_number(&f, uv, true, conv == 'X', false, left, zero,
                           width, prec, NULL);
            break;
        }

        case 'p': {
            unsigned long uv = (unsigned long)(uintptr_t)va_arg(ap, void *);

            str_fmt_number(&f, uv, true, false, false, left, zero,
                           width, prec, "0x");
            break;
        }

        default:                            /* 未知转换：原样输出 */
            str_fmt_putc(&f, '%');
            str_fmt_putc(&f, conv);
            break;
        }
    }

    if (buf != NULL && cap > 0U) {
        uint32_t end = (f.pos < cap) ? f.pos : (cap - 1U);

        buf[end] = '\0';
    }
    return f.total;
}

/* libc_vsnprintf 的可变参数包装：参数与返回值语义完全一致；宏 snprintf 的实现。 */
int libc_snprintf(char *buf, uint32_t cap, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = libc_vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

/* sprintf 的无界版本：cap 取最大值，调用方必须保证 buf 足够大。 */
int libc_sprintf(char *buf, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = libc_vsnprintf(buf, UINT32_MAX, fmt, ap);
    va_end(ap);
    return n;
}
