/*
 * string_stream.c - 内存字符串字节流
 *
 * 纯内存搬运，无动态分配；buffer 生命周期由调用方负责。
 */

#include "string_stream.h"

#include <string.h>

/* ============================== 回调 ============================== */

/*
 * 字节流读回调：从 buf[pos] 顺序拷贝至多 len 字节并前移 pos。
 * 返回值遵循 stream_t 契约：>0 实际字节数；<0 表示 EOF/未打开/参数错误。
 * 与硬件流不同，本流没有“超时”概念（timeout_ms 被忽略），读完后直接
 * 返回 -1，让上层把字符串输入当作有限流而不是可等待设备。
 * 不会越界：n 取剩余长度与 len 的较小值；pos 只前进不后退。
 */
static int ss_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    string_stream_t *ss = (string_stream_t *)s;
    uint32_t n;

    (void)timeout_ms;                       /* 纯内存流：从不等待 */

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

/*
 * 字节流写回调：把数据追加到 len 处，并始终为结尾 '\0' 预留 1 字节。
 * 返回实际写入字节数（len 超出剩余空间时截断并如实返回）；len 为 0 返回 0；
 * 无可写空间、只读绑定或参数非法返回 -1。
 * 不自动扩容，调用方需保证 cap 足够；每次写入后维护 NUL 结尾，
 * 便于 string_stream_data 直接当 C 字符串使用。
 * 非重入：同一 string_stream_t 不能并发写。
 */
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

/* stream_t close 适配：转调 string_stream_close，总是返回 0（幂等）。 */
static int ss_close_cb(stream_t *s)
{
    string_stream_close((string_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

/*
 * 公共绑定：记录缓冲、容量、有效长度与读写位置，并填充 stream_t 回调表。
 * 不拷贝也不分配 buffer，所有权始终在调用方；本函数不写 buf，
 * 由 open 系列按需补 '\0'。writable 决定后续 write/reset 的行为。
 */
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

/*
 * 只读绑定：直接引用 text（不拷贝），len 为有效字节数，writable=false。
 * 返回 0 成功；ss/text 为 NULL 返回 -1。调用方必须保证 text 在流使用期间有效。
 * 注意 len 由调用方给出，不会自动 strlen；传错长度可能导致越界读取。
 */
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

/* 只写绑定：len 从 0 开始，cap 含结尾 '\0'；等价于 open(ss, buf, cap, 0)。 */
int string_stream_open_write(string_stream_t *ss, char *buf, uint32_t cap)
{
    return string_stream_open(ss, buf, cap, 0U);
}

/*
 * 读写绑定：buf 中已有 init_len 字节数据，可继续追加。
 * 返回 0 成功；参数非法或 init_len+1 > cap（没有空间放 '\0'）返回 -1。
 * 会清零结构体并在 buf[init_len] 写 '\0'；要求前 init_len 字节确实有效，
 * 且剩余空间足够写入结尾符。
 */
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

/*
 * 复位：读位置归零；可写时同时清空 len 并把 buf[0] 置 '\0'。
 * 只读绑定只复位读位置，保留原文本。不释放/不重新分配 buffer；
 * ss 为 NULL 时忽略。
 */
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

/* 只把读位置回到开头，不清空已写内容；ss 为 NULL 时忽略。 */
void string_stream_rewind(string_stream_t *ss)
{
    if (ss != NULL) {
        ss->pos = 0U;
    }
}

/* 返回有效数据长度（只读为绑定长度，可写为已写入长度）；ss 为 NULL 返回 0。 */
uint32_t string_stream_len(const string_stream_t *ss)
{
    return (ss != NULL) ? ss->len : 0U;
}

/* 返回缓冲首地址；ss 为 NULL 返回 NULL。只读绑定不保证原文本已以 '\0' 结尾。 */
const char *string_stream_data(const string_stream_t *ss)
{
    return (ss != NULL) ? ss->buf : NULL;
}

/* 查询是否已绑定；ss 为 NULL 返回 false。 */
bool string_stream_opened(const string_stream_t *ss)
{
    return (ss != NULL) && ss->opened;
}

/*
 * 关闭流：置 opened=false 并复位读位置，可重复调用；不释放 buffer（调用方所有）。
 * 关闭后 len/data 仍可查询，但 read/write 会因 opened=false 返回 -1。
 */
void string_stream_close(string_stream_t *ss)
{
    if (ss == NULL || !ss->opened) {
        return;
    }
    ss->opened = false;
    ss->pos = 0U;
}
