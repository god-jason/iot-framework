/*
 * var_json_internal.h - var_json / var_json_stream 共享的内部打印原语
 *
 * 只供 src/variant 内部使用，不对外导出。
 * 输出缓冲区由 ros_mem 管理；调用者用 ros_mem_free(o.buf) 释放。
 */

#ifndef VAR_JSON_INTERNAL_H
#define VAR_JSON_INTERNAL_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 嵌套深度上限（防止环形引用导致无限递归） */
#ifndef VAR_JSON_MAX_DEPTH
#define VAR_JSON_MAX_DEPTH  8U
#endif

/* 序列化输出缓冲：buf 按需倍增扩容，len 不含结尾 '\0' */
typedef struct {
    char    *buf;
    uint32_t len;
    uint32_t cap;
} json_out_t;

/* 追加原始字节 / 单字符 / C 字符串 */
bool json_out_put(json_out_t *o, const char *s, uint32_t n);
bool json_out_putc(json_out_t *o, char c);
bool json_out_puts(json_out_t *o, const char *s);

/* 追加带引号转义的 JSON 字符串 */
bool json_out_put_string(json_out_t *o, const char *s);

/* 追加整数（十进制） */
bool json_out_put_i64(json_out_t *o, int64_t v);
bool json_out_put_u64(json_out_t *o, uint64_t v);

/* 追加浮点（digits 为有效数字位数；自行拼装，不依赖 %f） */
bool json_out_put_double(json_out_t *o, double v, uint32_t digits);

#ifdef __cplusplus
}
#endif

#endif /* VAR_JSON_INTERNAL_H */
