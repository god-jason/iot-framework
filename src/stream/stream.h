/*
 * stream.h - 字节流抽象
 *
 * 把任务的输入输出与具体硬件/传输解耦：UART、控制台、管道、TCP 连接等
 * 只需实现 read / write / close 三个回调，就能作为统一的字节流被
 * shell、协议引擎（ymodem）、JSON 流式接口等复用。
 *
 * 回调约定：
 *   read  : >0 实际读到的字节数；0 暂时无数据（或对端暂无数据）；
 *           <0 输入关闭 / 错误（调用方视为 EOF）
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

typedef struct stream stream_t;

struct stream {
    int  (*read)(stream_t *s, void *buf, uint32_t len);
    int  (*write)(stream_t *s, const void *buf, uint32_t len);
    int  (*close)(stream_t *s);        /* 可为 NULL */
    void *user;                        /* 实现私有上下文，可为 NULL */
    /*
     * 可选：运行时调整"读等待超时"（毫秒）。
     * 为 NULL 表示该流不支持动态调整（调用方只能沿用创建时的超时值）。
     * 典型用途：Modbus RTU 需要"首字节用响应超时、后续字节用 3.5T 帧间隔"。
     */
    int  (*set_timeout)(stream_t *s, uint32_t timeout_ms);
};

/* ============================== 基本读写（inline） ============================== */

/* 读最多 len 字节；返回 >0 字节数、0 无数据、<0 失败/关闭 */
static inline int stream_read(stream_t *s, void *buf, uint32_t len)
{
    if (s == NULL || s->read == NULL || buf == NULL || len == 0U) {
        return -1;
    }
    return s->read(s, buf, len);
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

/*
 * 调整流的读等待超时（毫秒）。
 * 流未实现 set_timeout 时返回 -1（调用方应视为"超时不可调"）。
 */
static inline int stream_set_timeout(stream_t *s, uint32_t timeout_ms)
{
    if (s == NULL || s->set_timeout == NULL) {
        return -1;
    }
    return s->set_timeout(s, timeout_ms);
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
int stream_getchar(stream_t *s);                        /* 读 1 字节，无数据时等待 */
int stream_gets(stream_t *s, char *buf, uint32_t cap);  /* 读一行（去 CR/LF） */
int stream_scanf(stream_t *s, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_H */
