#ifndef LIBC_IO_H
#define LIBC_IO_H

/*
 * io.h - stdio 风格封装（标准库替代层）
 *
 * 固定使用 ros_stdio()（当前任务 stdio，未绑定则默认），转发到 stream_*；
 * ros_io.h 只保留流绑定/默认流管理等内核接口。
 */

#include <stdint.h>

#include "ros_io.h"
#include "stream.h"

/* 输出 1 字节 */
static inline int libc_putchar(int c)
{
    return stream_putchar(ros_stdio(), c);
}

/* 输出字符串并追加换行 */
static inline int libc_puts(const char *s)
{
    return stream_println(ros_stdio(), s);
}

/* 格式化输出（变参：实现见 libc/io.c，转发 stream_vprintf） */
int libc_printf(const char *fmt, ...);

/* 读 1 字节，无数据时等待 */
static inline int libc_getchar(void)
{
    return stream_getchar(ros_stdio());
}

/*
 * 读一行（去掉 CR/LF），返回长度。
 * 指针缓冲请直接调用 stream_gets_cap(ros_stdio(), buf, cap)。
 */
static inline int libc_gets(char *buf)
{
    return stream_gets(ros_stdio(), buf);
}

/* 支持 %d %u %x %s %c %%（实现见 libc/io.c，转发 stream_vscanf） */
int libc_scanf(const char *fmt, ...);

#endif /* LIBC_IO_H */
