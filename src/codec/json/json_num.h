#ifndef JSON_NUM_H
#define JSON_NUM_H

/*
 * json_num.h - JSON/物模型数值文本解析
 *
 * 仅 JSON 物模型解析使用：允许首尾空白、可选寄存器类型前缀（H/I/C/D，忽略）
 * 和 0x 十六进制；普通 libc 数值转换（strtol/atoi 等）不尝试十六进制前缀。
 */

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 解析整数文本，输出符号和绝对值（可覆盖 INT64_MIN）。
 * 支持：首尾空白、H/I/C/D 前缀、十进制 ±、十六进制 0x（不接受符号）。
 * 成功返回 true；非法字符或溢出返回 false。
 */
bool json_parse_int64(const char *s, bool *neg, uint64_t *mag);

#ifdef __cplusplus
}
#endif

#endif /* JSON_NUM_H */
