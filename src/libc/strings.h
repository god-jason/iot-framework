#ifndef STRINGS_H
#define STRINGS_H

/*
 * strings.h - 通用字符串处理（以原地操作为主，libc_strdup 例外）
 *
 * 从项目内各组件反复手写的字符串逻辑中提取：
 *   - 前缀判断
 *   - 裁剪首尾空白
 *   - 字符大小写转换、跳过空白
 *
 * 大小写不敏感比较、安全拷贝与数值格式化由本模块实现，并通过 libc.h
 * 的宏替换标准库名字（strcasecmp/strncasecmp/strlcpy/snprintf/sprintf 等）：
 *   libc_strcasecmp / libc_strncasecmp
 *   libc_strlcpy（复制字符串统一使用，不再用 snprintf + "%s"）
 *   libc_vsnprintf / libc_snprintf / libc_sprintf
 *   strdup（宏映射到 libc_strdup，内存来自 malloc）
 *
 * 对外约定：C 标准同名接口只通过 libc.h 的宏使用标准名；无标准等价的
 * 辅助接口统一使用 str_ 前缀（str_starts_with / str_trim ...），
 * libc_ 前缀仅保留在本层实现与宏映射中。
 *
 * 约定：所有接口对 NULL 入参安全（除明确要求可写的缓冲外）；
 *       需要写入的接口在 size 为 0 时不做任何写入。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---------------- 判断 / 拷贝 / 编辑 ---------------- */

/*
 * 大小写不敏感比较（等价 POSIX strcasecmp）。
 * 仅折叠 ASCII A-Z；返回 0 表示相等，非 0 表示不等（不做三向字典序）。
 */
int libc_strcasecmp(const char *a, const char *b);

/* 大小写不敏感比较前 n 个字符（等价 POSIX strncasecmp）。 */
int libc_strncasecmp(const char *a, const char *b, uint32_t n);

/*
 * 前缀判断（大小写敏感）。
 * 替代：手写 strlen + strncmp 切片；不拷贝、不分配内存。
 */
bool str_starts_with(const char *s, const char *prefix);

/*
 * 安全拷贝字符串（等价 BSD strlcpy）。
 * 最多写 size-1 字节并补 '\0'；返回 strlen(src)（可大于 size-1，用于判断截断）。
 * dst 为 NULL 或 size 为 0 时不写；src 为 NULL 时按空串处理。
 */
size_t libc_strlcpy(char *dst, const char *src, size_t size);

/*
 * 复制字符串到堆（等价 strdup）。
 * 替代：libc strdup；内存来自 libc_malloc，避免与 libc malloc/free 混用。
 * 返回新分配的 '\0' 结尾副本；s 为 NULL 或内存不足时返回 NULL。
 * 注意：调用者必须使用 free() 手动释放。
 */
char *libc_strdup(const char *s);

/*
 * 去掉首尾空白（空格 / \t / \r / \n），原地修改。
 * 替代：非标准 strstrip，标准库无等价接口。
 * 注意：只处理上述 4 个字符，不等同 <ctype.h> isspace（不含 \v / \f）。
 * 返回处理后长度。
 */
uint32_t str_trim(char *s);

/*
 * 单字符大小写转换（非字母原样返回）。
 * 替代：<ctype.h> toupper / tolower，避免 locale 依赖与函数调用开销。
 */
static inline char str_upper_char(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}
static inline char str_lower_char(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

/*
 * 返回跳过前导空白后的指针（不修改原串）。
 * 替代：手写 isspace 循环；这里只跳过空格和 \t。
 */
static inline const char *str_skip_ws(const char *s)
{
    if (s == NULL) {
        return NULL;
    }
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    return s;
}

/* ---------------- 格式化输出 ---------------- */

int libc_vsnprintf(char *buf, uint32_t cap, const char *fmt, va_list ap);

/* libc_vsnprintf 的可变参数版本；是宏 snprintf 的实际实现。 */
int libc_snprintf(char *buf, uint32_t cap, const char *fmt, ...);

/* sprintf 的无界版本：调用方必须保证 buf 足够大；是宏 sprintf 的实现。 */
int libc_sprintf(char *buf, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* STRINGS_H */
