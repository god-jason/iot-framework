/*
 * json_in.h - JSON 流式反序列化（stream_t）
 * ============================================================================
 *
 * json_in_read() 从 stream_t 读取已就绪数据并解析，不阻塞等待；
 * 解析过程通过回调上报结构事件与标量值，适合处理长报文/流式协议。
 *
 * 说明：
 *   - 字符串（键/值）解码到调用方提供的 strbuf，超长视为错误；
 *   - 数字以原文（内部缓冲，回调期间有效）和 double 值同时上报；
 *   - 顶层只解析一个 JSON 值；完成后剩余字节留在流中，可 reset 后继续。
 */

#ifndef JSON_IN_H
#define JSON_IN_H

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
    JSON_IN_OK        = 0,
    JSON_IN_ERR_PARAM = -1,
    JSON_IN_ERR_IO    = -6
};

/* 容器嵌套深度上限 */
#ifndef JSON_IN_MAX_DEPTH
#define JSON_IN_MAX_DEPTH 16U
#endif

/*
 * 1 = 不支持 "\uXXXX" 转义（只接受 UTF-8 直写），可省约 250 B Flash；
 * 0 = 完整支持（含代理对）。
 */
#ifndef JSON_IN_NO_UNICODE
#define JSON_IN_NO_UNICODE 0
#endif

typedef enum {
    JSON_IN_ERROR = -1,  /* 语法/参数/缓冲错误 */
    JSON_IN_NONE  = 0,   /* 暂无数据 */
    JSON_IN_MORE  = 1,   /* 已消费部分数据，尚未完成 */
    JSON_IN_DONE  = 2    /* 一个完整 JSON 值解析完成 */
} json_in_status_e;

/*
 * 解析回调；未设置（NULL）的事件直接忽略。
 * on_member : 对象成员键（strbuf 内，回调期间有效）
 * on_item   : 数组元素开始，index 从 0 递增
 * on_number : raw 为数字原文（内部缓冲内，回调期间有效），value 为 double
 */
typedef struct {
    void (*on_object)(void *ctx);
    void (*on_object_end)(void *ctx);
    void (*on_array)(void *ctx);
    void (*on_array_end)(void *ctx);
    void (*on_member)(void *ctx, const char *key);
    void (*on_item)(void *ctx, uint32_t index);
    void (*on_string)(void *ctx, const char *str);
    void (*on_number)(void *ctx, const char *raw, double value);
    void (*on_boolean)(void *ctx, bool value);
    void (*on_null)(void *ctx);
} json_in_cb_t;

typedef struct {
    stream_t *io;
    const json_in_cb_t *cb;
    void     *ctx;

    char     *strbuf;       /* 键/字符串解码缓冲 */
    uint32_t  strcap;
    uint32_t  strlen;

    char      num[48];      /* 数字原文缓冲 */
    uint32_t  numlen;

    /* 解析状态（内部使用） */
    uint8_t   state;
    uint8_t   str_role;     /* 0=无 1=键 2=字符串值 */
    uint8_t   str_phase;    /* 字符串/转义/unicode 子状态 */
    uint8_t   uni_left;
    uint32_t  uni_cp;
    uint32_t  uni_high;
    bool      uni_combine;

    const char *lit_next;   /* 字面量剩余部分 */
    uint8_t    lit_kind;    /* 1=true 2=false 3=null */

    uint8_t   stack_type[JSON_IN_MAX_DEPTH];
    uint32_t  stack_index[JSON_IN_MAX_DEPTH];
    uint32_t  depth;

    bool      started;
    bool      done;
    bool      err;
} json_in_t;

/*
 * 初始化输入。
 * strbuf/strcap 用于解码键与字符串（cap 需 > 0）。成功返回 JSON_IN_OK。
 */
int json_in_init(json_in_t *s, stream_t *io, const json_in_cb_t *cb, void *ctx,
                 char *strbuf, uint32_t strcap);

/* 重置解析状态，复用同一配置与缓冲（用于连续解析多个 JSON 值） */
void json_in_reset(json_in_t *s);

/*
 * 读取流并解析，不阻塞等待。
 * timeout_ms 透传给 stream_read（0 或 STREAM_NO_WAIT 表示只取已就绪数据）。
 * 返回 json_in_status_e。
 */
int json_in_read(json_in_t *s, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif

#endif /* JSON_IN_H */
