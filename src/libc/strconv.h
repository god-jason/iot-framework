/*
 * strconv.h - 数值/进制转换的 libc 实现
 * ============================================================================
 *
 * 提供与 C 标准库语义一致的 strto* / ato* / itoa / utoa 实现，由 libc.h
 * 通过宏映射为标准库名字（strtol/strtod/itoa/...）。业务代码按 C 库习惯
 * 书写即可，不链接 newlib 的 strto* 家族。
 *
 * 语义要点（与 C 标准一致）：
 *   - 跳过前导空白，可选 '+'/'-'，按指定 base 解析；
 *   - endptr 指向第一个未消费字符，无数字时指向输入起点；
 *   - 溢出时返回对应类型的最大/最小值并置 errno=ERANGE；
 *   - strtod/strtof 额外识别 inf/infinity/nan。
 */

#ifndef STRCONV_H
#define STRCONV_H

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------------- libc 兼容接口（libc.h 宏映射） ---------------------- */

/*
 * 语义与 libc 保持一致（前导空白、可选符号、base 0/2..36、endptr、
 * 溢出置 errno=ERANGE）；实现完全由本模块提供，不链接 newlib strto*。
 */
long libc_strtol(const char *nptr, char **endptr, int base);
unsigned long libc_strtoul(const char *nptr, char **endptr, int base);
long long libc_strtoll(const char *nptr, char **endptr, int base);
unsigned long long libc_strtoull(const char *nptr, char **endptr, int base);
double libc_strtod(const char *nptr, char **endptr);
float libc_strtof(const char *nptr, char **endptr);

/* atoi/atol/atoll 等价于对应 strto* 的 base 10、endptr=NULL */
int libc_atoi(const char *nptr);
long libc_atol(const char *nptr);
long long libc_atoll(const char *nptr);
double libc_atof(const char *nptr);

/*
 * itoa/utoa（非标准扩展）：把整数写入 str（调用方保证空间足够），
 * base 2..36；itoa 仅在 base 10 时输出负号，其它进制按 32 位无符号解释。
 */
char *libc_itoa(int value, char *str, int base);
char *libc_utoa(unsigned int value, char *str, int base);

#ifdef __cplusplus
}
#endif

#endif /* STRCONV_H */
