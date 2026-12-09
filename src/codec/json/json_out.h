/*
 * json_out.h - JSON 流式序列化（stream_t）
 * ============================================================================
 *
 * 按 "容器状态机" 逐段写 JSON，自动处理逗号/冒号，不构造整串文本：
 *   - object_begin/end、array_begin/end 管理嵌套；
 *   - put_key 设置对象成员键；
 *   - put_* / push_* 写入标量值（push_* 是数组元素语义的等价接口）；
 *   - 直接逐段写入 stream_t，不构造整串文本。
 *
 * 浮点：定点输出，最多 6 位小数；NaN/Inf 以及 |v| >= 1e19 的有限值输出 null。
 * 需要原样保留大整数时请使用 put_int/put_uint，不要走 put_number。
 */

#ifndef JSON_OUT_H
#define JSON_OUT_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 返回码。
 * 数值与 struct.h 的 ST_* 保持一致，便于调用方与其它模块统一判断。
 */
enum {
    JSON_OUT_OK        = 0,
    JSON_OUT_ERR_PARAM = -1,
    JSON_OUT_ERR_IO    = -6
};

/* 容器嵌套深度上限 */
#ifndef JSON_OUT_MAX_DEPTH
#define JSON_OUT_MAX_DEPTH 16U
#endif

/* 容器栈帧：0=object，1=array */
typedef struct {
    uint8_t type;
    bool    first;      /* 当前容器尚未写入元素 */
} json_out_frame_t;

typedef struct {
    stream_t *io;       /* 目标流 */
    json_out_frame_t stack[JSON_OUT_MAX_DEPTH];
    uint32_t  depth;    /* 已进入的容器个数 */
    bool      key_pending; /* 对象中已写键，等待值 */
    bool      started;  /* 顶层值已开始 */
    bool      done;     /* 顶层值已完成 */
    bool      err;      /* 发生错误 */
} json_out_t;

/*
 * 初始化输出，所有内容直接写入 io。
 * 成功返回 JSON_OUT_OK。
 */
int json_out_init(json_out_t *s, stream_t *io);

/* 结束输出；文档不完整（容器未闭合/根值未完成）返回 JSON_OUT_ERR_PARAM */
int json_out_deinit(json_out_t *s);

/* 容器 */
int json_out_object_begin(json_out_t *s);
int json_out_object_end(json_out_t *s);
int json_out_array_begin(json_out_t *s);
int json_out_array_end(json_out_t *s);

/*
 * 原始字节 / 单字符（不自动加引号或分隔符）。
 * 注意：put_raw/putc 绕过容器状态机，不会更新逗号/键状态，不能与 put_* 混用。
 */
int json_out_put_raw(json_out_t *s, const char *p, uint32_t n);
int json_out_putc(json_out_t *s, char c);

/*
 * 计数流写回调：只累加字节数（s->user 指向 uint32_t）。
 * 用于先统计容量、再分配缓冲区输出。
 */
static inline int json_count_write(stream_t *s, const void *p, uint32_t n)
{
    (void)p;
    *(uint32_t *)s->user += n;
    return (int)n;
}

/* 对象成员键（自动补逗号，并写 ':'） */
int json_out_put_key(json_out_t *s, const char *key);

/* 标量值（对象中需先 put_key） */
int json_out_put_string(json_out_t *s, const char *str);
/* 定长字符串：最多读取 cap-1 字节或遇 '\0'（用于 char 数组字段） */
int json_out_put_string_n(json_out_t *s, const char *str, uint32_t cap);
/* 显式长度字符串：恰好读取 len 字节（用于 char* + 长度的场景） */
int json_out_put_string_len(json_out_t *s, const char *str, uint32_t len);
int json_out_put_number(json_out_t *s, double v);
int json_out_put_int(json_out_t *s, int64_t v);
int json_out_put_uint(json_out_t *s, uint64_t v);
int json_out_put_boolean(json_out_t *s, bool v);
int json_out_put_null(json_out_t *s);

/* push_*：数组元素语义，与对应 put_* 完全等价（内联别名） */
static inline int json_out_push_string(json_out_t *s, const char *str)
{
    return json_out_put_string(s, str);
}
static inline int json_out_push_number(json_out_t *s, double v)
{
    return json_out_put_number(s, v);
}
static inline int json_out_push_int(json_out_t *s, int64_t v)
{
    return json_out_put_int(s, v);
}
static inline int json_out_push_uint(json_out_t *s, uint64_t v)
{
    return json_out_put_uint(s, v);
}
static inline int json_out_push_boolean(json_out_t *s, bool v)
{
    return json_out_put_boolean(s, v);
}
static inline int json_out_push_null(json_out_t *s)
{
    return json_out_put_null(s);
}

#ifdef __cplusplus
}
#endif

#endif /* JSON_OUT_H */
