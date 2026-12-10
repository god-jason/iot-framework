/*
 * io.c - stdio 风格变参封装（标准库替代层）
 */

#include "io.h"

#include <stdarg.h>

/* 固定使用 ros_stdio()（当前任务 stdio，未绑定则默认），转发到 stream 变参实现 */
int libc_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vprintf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}

int libc_scanf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vscanf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}
