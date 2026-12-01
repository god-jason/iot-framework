/*
 * json.h - JSON 基础原语（输出缓冲与转义）
 *
 * 只包含与 var_t 无关的通用 JSON 基础代码：
 *   - json_out_t：按需扩容的输出缓冲；
 *   - 原始字节 / 字符串 / 整数 / 浮点的 JSON 输出；
 *   - 嵌套深度上限 JSON_MAX_DEPTH。
 *
 * var_json.h / struct.h 在这之上做 var/struct 与 JSON 的映射。
 */

#ifndef JSON_H
#define JSON_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 嵌套深度上限（防止环形引用导致无限递归） */
#ifndef JSON_MAX_DEPTH
#define JSON_MAX_DEPTH  8U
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

#endif /* JSON_H */
