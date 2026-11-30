/*
 * string_stream.h - 内存字符串字节流
 *
 * 把一段内存包装成 stream_t，用于：
 *   - 把已有文本（JSON/AT 响应/脚本）喂给按字节流读取的模块；
 *   - 把模块的输出收集到固定缓冲里（不动态分配）；
 *   - 单元测试里构造确定性的输入输出。
 *
 * 语义：
 *   - 读：从 pos 顺序拷贝，耗尽后返回 -1（<0 = EOF，避免上层空转等待）；
 *   - 写：追加到 len 处，空间不足返回 -1（不会自动扩容）；
 *   - buffer 为调用方所有，本模块不分配、不释放。
 *
 * 典型用法：
 *   char buf[128];
 *   string_stream_t ss;
 *   string_stream_open_write(&ss, buf, sizeof(buf));
 *   stream_printf(string_stream_io(&ss), "%d", 42);
 *   // buf == "42"，string_stream_len(&ss) == 2
 */

#ifndef STRING_STREAM_H
#define STRING_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t base;            /* 必须是第一个成员（便于强转） */
    char    *buf;             /* 调用方提供的内存 */
    uint32_t cap;             /* 容量：可写时含结尾 '\0' 的字节数 */
    uint32_t len;             /* 有效数据长度 */
    uint32_t pos;             /* 读位置 */
    bool     writable;        /* 是否允许写入（只读绑定为 false） */
    bool     opened;
} string_stream_t;

/* 只读绑定：直接引用 text（不拷贝），len 为有效字节数 */
int  string_stream_open_read(string_stream_t *ss, const char *text,
                             uint32_t len);

/* 只写绑定：buf 为可写缓冲，cap 为总容量（含结尾 '\0'），初始 len = 0 */
int  string_stream_open_write(string_stream_t *ss, char *buf, uint32_t cap);

/*
 * 读写绑定：buf 中已有 init_len 字节数据，可继续追加。
 * 要求 init_len + 1 <= cap。
 */
int  string_stream_open(string_stream_t *ss, char *buf, uint32_t cap,
                        uint32_t init_len);

/* 复位：读写位置归零、写长度清空（只读绑定仅复位读位置） */
void string_stream_reset(string_stream_t *ss);

/* 把读位置回到开头（等价于复位读游标） */
void string_stream_rewind(string_stream_t *ss);

/* 已写入 / 绑定的有效字节数 */
uint32_t string_stream_len(const string_stream_t *ss);

/* 内容视图：总是以 '\0' 结尾（只读绑定请确保原文本已结尾，否则自行拷贝） */
const char *string_stream_data(const string_stream_t *ss);

bool string_stream_opened(const string_stream_t *ss);

/* 关闭（可重复调用）；不释放 buffer */
void string_stream_close(string_stream_t *ss);

/* 取 stream_t 接口 */
stream_t *string_stream_io(string_stream_t *ss);

#ifdef __cplusplus
}
#endif

#endif /* STRING_STREAM_H */
