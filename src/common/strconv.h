/*
 * strconv.h - 字符串与标量互转
 * ============================================================================
 *
 * 提供 bool / int / uint / int64 / uint64 / float / double 与字符串的
 * 双向转换，接口对称：
 *
 *   - strconv_to_xxx(s, &v)：严格解析整串（不跳过首尾空白），成功返回 true；
 *     语法与 strings.h 的 str_parse_xxx 一致：
 *       bool   : 1/0、on/off、true/false、yes/no（不区分大小写）
 *       整数   : 可选 '+'/'-'，十进制；无小数、无指数
 *       浮点   : 可选符号、小数、指数（如 "1.5e-3"）
 *   - strconv_from_xxx(buf, cap, v)：写入 NUL 结尾文本，返回字符数（不含
 *     '\0'）；buf 非法、空间不足或无法表示（NaN/Inf）返回 -1。
 *
 * 浮点输出为定点格式：最多 6 位小数，去掉末尾 0；|v| >= 1e19 视为不可
 * 表示（返回 -1）。
 *
 * 解析实现位于本模块（原 strings.h 的 str_parse_xxx 已迁入）；
 * int64/uint64 使用 libc strtoll/strtoull（不使用 locale，也不引入 FILE 表）。
 */

#ifndef STRCONV_H
#define STRCONV_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------ 字符串 -> 值 ------------------------------ */

bool strconv_to_bool(const char *s, bool *out);
bool strconv_to_int(const char *s, int32_t *out);
bool strconv_to_uint(const char *s, uint32_t *out);
bool strconv_to_int64(const char *s, int64_t *out);
bool strconv_to_uint64(const char *s, uint64_t *out);
bool strconv_to_float(const char *s, float *out);
bool strconv_to_double(const char *s, double *out);

/*
 * 宽松解析 64 位整数文本（用于模型/配置中的字符串数值）：
 *   - 允许首尾空白；
 *   - 可选寄存器类型前缀 H/I/C/D（忽略，前缀后仍按十进制）；
 *   - 十进制允许 +/-，十六进制 0x/0X 不接受符号；
 *   - 输出符号与绝对值，可覆盖 INT64_MIN。
 * 成功返回 true；非法字符或溢出返回 false。
 */
bool strconv_parse_int64(const char *s, bool *neg, uint64_t *mag);

/* ------------------------------ 值 -> 字符串 ------------------------------ */

int strconv_from_bool(char *buf, uint32_t cap, bool v);
int strconv_from_int(char *buf, uint32_t cap, int v);
int strconv_from_uint(char *buf, uint32_t cap, unsigned int v);
int strconv_from_int64(char *buf, uint32_t cap, int64_t v);
int strconv_from_uint64(char *buf, uint32_t cap, uint64_t v);
int strconv_from_float(char *buf, uint32_t cap, float v);
int strconv_from_double(char *buf, uint32_t cap, double v);

#ifdef __cplusplus
}
#endif

#endif /* STRCONV_H */
