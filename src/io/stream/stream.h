/*
 * stream.h - 字节流抽象
 *
 * 把任务的输入输出与具体硬件/传输解耦：UART、控制台、管道、TCP 连接等
 * 只需实现 read / write / close 三个回调，就能作为统一的字节流被
 * shell、协议引擎（ymodem）、JSON 流式接口等复用。
 *
 * 回调约定：
 *   read  : >0 实际读到的字节数；0 超时/暂无数据；<0 输入关闭 / 错误
 *           （调用方视为 EOF）。timeout_ms 控制等待：
 *             0           不等待，只取流内已缓存/已就绪的数据；
 *             STREAM_WAIT_FOREVER  永久等待；
 *             其余        最长等待的毫秒数。
 *   write : 返回写入字节数；<0 失败
 *   close : 释放底层资源；可为 NULL，表示无需关闭
 *
 * 基本读写（stream_read/write/puts/close）是 static inline，**不做任何
 * 默认流回落**：调用方必须显式给出 stream_t*（需要当前任务 stdio 时传
 * ros_stdio()）。格式化等复杂辅助在 stream.c。
 */

#ifndef STREAM_H
#define STREAM_H

#include <stdint.h>
#include <stdbool.h>
#include <stdarg.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 格式化输出 / 整行输入的缓冲大小（stream_printf / stream_gets 使用） */
#ifndef STREAM_PRINT_MAX
#define STREAM_PRINT_MAX    192U
#endif

#ifndef STREAM_LINE_MAX
#define STREAM_LINE_MAX     128U
#endif

#ifndef STREAM_WAIT_FOREVER
#define STREAM_WAIT_FOREVER 0xFFFFFFFF // 永久等待
#endif

#ifndef STREAM_NO_WAIT
#define STREAM_NO_WAIT      0U // 不等待
#endif

typedef struct stream stream_t;

struct stream {
    void *user;                        /* 实现私有上下文，可为 NULL */
    int  (*read)(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms);
    int  (*write)(stream_t *s, const void *buf, uint32_t len);
    int  (*close)(stream_t *s);        /* 可为 NULL */
};

/* ============================== 基本读写（inline） ============================== */

/*
 * 读最多 len 字节；返回 >0 字节数、0 超时/无数据、<0 失败/关闭。
 * timeout_ms：0 = 不等待；STREAM_WAIT_FOREVER = 永久等待；其余为毫秒数。
 */
static inline int stream_read(stream_t *s, void *buf, uint32_t len,
                              uint32_t timeout_ms)
{
    if (s == NULL || s->read == NULL || buf == NULL || len == 0U) {
        return -1;
    }
    return s->read(s, buf, len, timeout_ms);
}

/* 写 len 字节；返回写入字节数，<0 失败 */
static inline int stream_write(stream_t *s, const void *buf, uint32_t len)
{
    if (s == NULL || s->write == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    return s->write(s, buf, len);
}

/* 原样输出字符串（不追加换行）；返回写入字节数，<0 失败 */
static inline int stream_puts(stream_t *s, const char *str)
{
    if (str == NULL) {
        return -1;
    }
    return stream_write(s, str, (uint32_t)strlen(str));
}

/* 关闭流；close 回调为 NULL 视为无需关闭，返回 0 */
static inline int stream_close(stream_t *s)
{
    if (s == NULL) {
        return -1;
    }
    if (s->close == NULL) {
        return 0;
    }
    return s->close(s);
}

/* ============================== stdio 风格（stream.c） ============================== */

int stream_putchar(stream_t *s, int c);                 /* 输出 1 字节 */
int stream_println(stream_t *s, const char *str);       /* 输出字符串+换行 */
int stream_printf(stream_t *s, const char *fmt, ...);
int stream_vprintf(stream_t *s, const char *fmt, va_list ap);  /* 变参版本 */
int stream_getchar(stream_t *s);                        /* 读 1 字节，无数据时等待 */
/* 读一行（去 CR/LF）的内部实现，需显式给容量 */
int stream_gets_cap(stream_t *s, char *buf, uint32_t cap);

/*
 * 读一行（去 CR/LF），返回行长；输入结束且无数据时返回 -1。
 * 宏形式：用 sizeof(buf) 推导容量，仅适用于数组缓冲；
 * 指针缓冲请直接调用 stream_gets_cap(s, buf, cap)。
 */
#define stream_gets(s, buf) stream_gets_cap((s), (buf), (uint32_t)sizeof(buf))
int stream_scanf(stream_t *s, const char *fmt, ...);
int stream_vscanf(stream_t *s, const char *fmt, va_list ap);   /* 变参版本 */

#ifdef __cplusplus
}
#endif

#endif /* STREAM_H */
