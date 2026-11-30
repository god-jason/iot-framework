/*
 * string_stream.c - 内存字符串字节流
 *
 * 纯内存搬运，无动态分配；buffer 生命周期由调用方负责。
 */

#include "string_stream.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int ss_read(stream_t *s, void *buf, uint32_t len)
{
    string_stream_t *ss = (string_stream_t *)s;
    uint32_t n;

    if (ss == NULL || !ss->opened || buf == NULL || len == 0U) {
        return -1;
    }
    if (ss->pos >= ss->len) {
        return -1;                          /* 读完了：<0 = EOF */
    }
    n = ss->len - ss->pos;
    if (n > len) {
        n = len;
    }
    memcpy(buf, ss->buf + ss->pos, n);
    ss->pos += n;
    return (int)n;
}

static int ss_write(stream_t *s, const void *buf, uint32_t len)
{
    string_stream_t *ss = (string_stream_t *)s;
    uint32_t room;

    if (ss == NULL || !ss->opened || !ss->writable || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    /* 预留 1 字节给结尾 '\0' */
    room = (ss->len < ss->cap) ? (ss->cap - ss->len - 1U) : 0U;
    if (room == 0U) {
        return -1;                          /* 空间不足：不自动扩容 */
    }
    if (len > room) {
        len = room;                         /* 尽量写满，如实返回 */
    }
    memcpy(ss->buf + ss->len, buf, len);
    ss->len += len;
    ss->buf[ss->len] = '\0';
    return (int)len;
}

static int ss_close_cb(stream_t *s)
{
    string_stream_close((string_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void ss_bind(string_stream_t *ss, char *buf, uint32_t cap,
                    uint32_t len, bool writable)
{
    ss->buf = buf;
    ss->cap = cap;
    ss->len = len;
    ss->pos = 0U;
    ss->writable = writable;
    ss->opened = true;
    ss->base.read = ss_read;
    ss->base.write = ss_write;
    ss->base.close = ss_close_cb;
    ss->base.user = ss;
}

int string_stream_open_read(string_stream_t *ss, const char *text,
                            uint32_t len)
{
    if (ss == NULL || text == NULL) {
        return -1;
    }
    memset(ss, 0, sizeof(*ss));
    ss_bind(ss, (char *)text, len, len, false);
    return 0;
}

int string_stream_open_write(string_stream_t *ss, char *buf, uint32_t cap)
{
    return string_stream_open(ss, buf, cap, 0U);
}

int string_stream_open(string_stream_t *ss, char *buf, uint32_t cap,
                       uint32_t init_len)
{
    if (ss == NULL || buf == NULL || cap == 0U || init_len + 1U > cap) {
        return -1;
    }
    memset(ss, 0, sizeof(*ss));
    ss_bind(ss, buf, cap, init_len, true);
    ss->buf[init_len] = '\0';
    return 0;
}

void string_stream_reset(string_stream_t *ss)
{
    if (ss == NULL) {
        return;
    }
    ss->pos = 0U;
    if (ss->writable) {
        ss->len = 0U;
        if (ss->buf != NULL && ss->cap > 0U) {
            ss->buf[0] = '\0';
        }
    }
}

void string_stream_rewind(string_stream_t *ss)
{
    if (ss != NULL) {
        ss->pos = 0U;
    }
}

uint32_t string_stream_len(const string_stream_t *ss)
{
    return (ss != NULL) ? ss->len : 0U;
}

const char *string_stream_data(const string_stream_t *ss)
{
    return (ss != NULL) ? ss->buf : NULL;
}

bool string_stream_opened(const string_stream_t *ss)
{
    return (ss != NULL) && ss->opened;
}

void string_stream_close(string_stream_t *ss)
{
    if (ss == NULL || !ss->opened) {
        return;
    }
    ss->opened = false;
    ss->pos = 0U;
}

stream_t *string_stream_io(string_stream_t *ss)
{
    return (ss != NULL) ? &ss->base : NULL;
}
