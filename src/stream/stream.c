/*
 * stream.c - 字节流的 stdio 风格辅助
 *
 * 基本读写（stream_read/write/puts/close）已改为 stream.h 中的 static
 * inline；本文件只保留需要缓冲区/变参的辅助函数，全部显式接收 stream_t*，
 * 不做默认流回落（调用方需要当前任务 stdio 时传 ros_stdio()）。
 */

#include "stream.h"
#include "ros_io.h"     /* ros_stdio()：ros_printf / ros_scanf 的默认流 */
#include "strings.h"
#include "ros_task.h"   /* ros_sleep_ms */
#include "ros_sched.h"  /* ros_current_task */

#include <stdio.h>
#include <stdlib.h>

/* ============================== stdio 风格 ============================== */

/*
 * 读一个字节。先做一次非阻塞探测（timeout=0），无数据且需要等待时
 * 让出 CPU 后重试，避免依赖具体流的阻塞实现（uart/net 永久等待会在
 * 内部忙等，协作式调度下会饿死其它任务）。
 */
static int stream_read_char(stream_t *s, bool wait)
{
    unsigned char c;

    if (s == NULL || s->read == NULL) {
        return -1;
    }
    for (;;) {
        int n = s->read(s, &c, 1U, 0U);

        if (n > 0) {
            return (int)c;
        }
        if (n < 0) {
            return -1;
        }
        if (!wait || ros_current_task == NULL) {
            return -1;              /* 非阻塞 / 无任务上下文：视为无数据 */
        }
        ros_sleep_ms(1U);
    }
}

/* 输出 1 字节；返回 1 或 -1 */
int stream_putchar(stream_t *s, int c)
{
    unsigned char ch = (unsigned char)c;

    return stream_write(s, &ch, 1U);
}

/* 输出字符串并追加 '\n'；返回写入总字节数（含换行），失败 -1 */
int stream_println(stream_t *s, const char *str)
{
    int w;

    if (str == NULL) {
        return -1;
    }
    w = stream_write(s, str, (uint32_t)strlen(str));
    if (w < 0) {
        return -1;
    }
    if (stream_write(s, "\n", 1U) < 0) {
        return -1;
    }
    return w + 1;
}

static int stream_vprintf(stream_t *s, const char *fmt, va_list ap)
{
    char buf[STREAM_PRINT_MAX];
    int n;

    if (fmt == NULL) {
        return -1;
    }
    n = str_vsnprintf(buf, sizeof(buf), fmt, ap);
    if (n < 0) {
        return -1;
    }
    if ((uint32_t)n >= sizeof(buf)) {
        n = (int)sizeof(buf) - 1;   /* 超长：输出截断部分 */
    }
    return stream_write(s, buf, (uint32_t)n);
}

int stream_printf(stream_t *s, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vprintf(s, fmt, ap);
    va_end(ap);
    return n;
}

/* 读 1 字节；无数据时在有任务上下文的情况下让出 CPU 等待，EOF 返回 -1 */
int stream_getchar(stream_t *s)
{
    return stream_read_char(s, true);
}

/*
 * 读一行：丢弃 '\r'，遇 '\n' 结束；超长部分被截断（buf 始终以 '\0' 结尾）。
 * 返回行长，输入结束且没有任何字节时返回 -1。
 */
int stream_gets(stream_t *s, char *buf, uint32_t cap)
{
    uint32_t n = 0U;

    if (buf == NULL || cap == 0U || s == NULL || s->read == NULL) {
        return -1;
    }
    for (;;) {
        int c = stream_read_char(s, true);

        if (c < 0) {
            if (n == 0U) {
                return -1;      /* 输入结束 */
            }
            break;
        }
        if (c == '\n') {
            break;
        }
        if (c == '\r') {
            continue;
        }
        if (n + 1U < cap) {
            buf[n++] = (char)c;
        }
    }
    buf[n] = '\0';
    return (int)n;
}

/*
 * 行式 scanf：先读一整行到 STREAM_LINE_MAX，再按格式解析。
 * 支持 %d %u %x %s %c %%（%s 可带宽度，如 %16s），返回成功赋值的项数。
 */
static int stream_vscanf(stream_t *s, const char *fmt, va_list ap)
{
    char line[STREAM_LINE_MAX];
    const char *f;
    const char *p;
    int assigned = 0;

    if (fmt == NULL || stream_gets(s, line, sizeof(line)) < 0) {
        return -1;
    }

    f = fmt;
    p = line;
    while (*f != '\0') {
        if (*f == ' ' || *f == '\t') {
            p = str_skip_ws(p);
            f++;
            continue;
        }
        if (*f == '%') {
            bool is_c;
            bool is_s;
            long width = 0;

            f++;
            if (*f == '%') {
                if (*p != '%') {
                    break;
                }
                p++;
                f++;
                continue;
            }
            /* 可选字段宽度：%32s / %c 前的数字 */
            while (*f >= '0' && *f <= '9') {
                width = width * 10L + (long)(*f - '0');
                if (width > (long)(STREAM_LINE_MAX - 1)) {
                    width = (long)(STREAM_LINE_MAX - 1);
                }
                f++;
            }
            is_c = (*f == 'c');
            is_s = (*f == 's');
            if (!is_c && !is_s && *f != 'd' && *f != 'u' &&
                *f != 'x' && *f != 'X') {
                break;              /* 不支持的类型：停止解析 */
            }
            if (!is_c) {
                p = str_skip_ws(p);
            }
            if (is_c) {
                if (*p == '\0') {
                    break;
                }
                *(va_arg(ap, char *)) = *p++;
            } else if (is_s) {
                char *dst = va_arg(ap, char *);
                long n = 0;
                long limit = (width > 0) ? width : (long)(STREAM_LINE_MAX - 1);

                while (*p != '\0' && *p != ' ' && *p != '\t' && n < limit) {
                    dst[n++] = *p++;
                }
                dst[n] = '\0';
                if (n == 0) {
                    break;
                }
            } else {
                char *end = NULL;
                long v;

                if (*p == '\0') {
                    break;
                }
                v = (*f == 'd') ? strtol(p, &end, 10)
                                : (long)strtoul(p, &end,
                                                (*f == 'x' || *f == 'X') ? 16
                                                                         : 10);
                if (end == p) {
                    break;
                }
                if (*f == 'd') {
                    *(va_arg(ap, int *)) = (int)v;
                } else {
                    *(va_arg(ap, unsigned int *)) = (unsigned int)v;
                }
                p = end;
            }
            assigned++;
            f++;
            continue;
        }

        /* 普通字符：必须与输入一致 */
        if (*p != *f) {
            break;
        }
        p++;
        f++;
    }
    return assigned;
}

int stream_scanf(stream_t *s, const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vscanf(s, fmt, ap);
    va_end(ap);
    return n;
}

/* ============================== ros_io 兼容封装 ============================== */

/*
 * ros_printf / ros_scanf 声明在 src/rtos/ros_io.h（属于默认 stdio 的兼容
 * 接口），实现放在这里，以便复用文件内的 static 变参解析（vprintf/vscanf）。
 */

int ros_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vprintf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}

int ros_scanf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vscanf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}
