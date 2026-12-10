#ifndef STRINGS_H
#define STRINGS_H

/*
 * strings.h - 通用字符串处理（以原地操作为主，str_dup 例外）
 *
 * 从项目内各组件反复手写的字符串逻辑中提取：
 *   - 大小写不敏感比较 / 前后缀判断
 *   - 安全拷贝、裁剪首尾空白、去掉行尾 CR/LF
 *   - 严格数字解析、布尔文本解析
 *   - 原地切分、字符大小写转换、跳过空白
 *
 * 本模块同时作为 libc/POSIX 字符串接口的替代层：裸机不链接 newlib 的
 * 格式化引擎，且 strcasecmp/strdup/strtok_r 等接口并非所有工具链都提供，
 * 组件的字符串操作统一走这里，避免直接依赖下列标准接口：
 *   str_icmp / str_nicmp        ← strcasecmp / strncasecmp（布尔语义）
 *   str_copy                    ← strncpy / strlcpy（总是 '\0' 结尾）
 *   str_dup                     ← strdup（改用 ros_mem_malloc）
 *   str_to_upper / str_to_lower ← toupper / tolower 循环（仅 ASCII）
 *   str_split                   ← strtok / strtok_r（可重入）
 *   str_vsnprintf / str_snprintf ← vsnprintf / snprintf（不链接 newlib）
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

/* ---------------- 比较 / 判断 ---------------- */

/*
 * 大小写不敏感比较（等价 strcasecmp 的布尔版）。
 * 替代：POSIX strcasecmp / Windows stricmp；只表示“是否相等”，
 *       不做三向字典序比较，因此返回 bool 而非 int。
 */
bool str_icmp(const char *a, const char *b);

/*
 * 大小写不敏感比较前 n 个字符。
 * 替代：POSIX strncasecmp（同样是布尔语义，不做三向比较）。
 * 差异：任一方先遇到 '\0' 即返回 true（只判断共同前缀），
 *       可安全用于不保证长度的缓冲。
 */
bool str_nicmp(const char *a, const char *b, uint32_t n);

/*
 * 前缀 / 后缀判断（大小写敏感）。
 * 替代：手写 strlen + strncmp / strcmp 切片；不拷贝、不分配内存。
 */
bool str_starts_with(const char *s, const char *prefix);
bool str_ends_with(const char *s, const char *suffix);

/*
 * 是否非空且全部为十进制数字。
 * 替代：手写 <ctype.h> isdigit 循环；不依赖 locale，空串返回 false。
 */
bool str_is_digits(const char *s);

/* ---------------- 拷贝 / 编辑 ---------------- */

/*
 * 安全拷贝：最多写 size-1 字节并补 '\0'。
 * 替代：strncpy / BSD strlcpy。语义是 memset + strncpy 的常用组合，
 *       但保证截断时仍以 '\0' 结尾（strncpy 不保证）。
 * 返回写入长度（不含 '\0'），可与 strlen(src) 比较判断是否截断；
 * src 为 NULL 时返回 0 并写空串。
 */
uint32_t str_copy(char *dst, uint32_t size, const char *src);

/*
 * 复制字符串到堆（等价 strdup）。
 * 替代：libc strdup；内存来自 ros_mem_malloc，避免与 libc malloc/free 混用。
 * 返回新分配的 '\0' 结尾副本；s 为 NULL 或内存不足时返回 NULL。
 * 注意：调用者必须使用 free() 手动释放。
 */
char *str_dup(const char *s);

/*
 * 去掉首尾空白（空格 / \t / \r / \n），原地修改。
 * 替代：非标准 strstrip，标准库无等价接口。
 * 注意：只处理上述 4 个字符，不等同 <ctype.h> isspace（不含 \v / \f）。
 * 返回处理后长度。
 */
uint32_t str_trim(char *s);

/*
 * 去掉行尾的 \r / \n（原地），返回处理后长度。
 * 替代：手写 chomp；标准库无等价接口。
 */
uint32_t str_strip_eol(char *s);

/*
 * 原地转大写 / 小写，返回字符串长度。
 * 替代：toupper / tolower 逐字符循环；仅处理 ASCII，不依赖 locale。
 */
uint32_t str_to_upper(char *s);
uint32_t str_to_lower(char *s);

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

/*
 * 原地切分：把分隔符替换为 '\0'，items 保存各段起点。
 * 替代：strtok / strtok_r。可重入、无静态状态，也不依赖非标准 strsep。
 * 连续分隔符产生的空段（含末尾空段）会被跳过；最多返回 max_items 段。
 * 返回实际段数；items 或 s 为 NULL 时返回 0。
 */
uint32_t str_split(char *s, char delim, char **items, uint32_t max_items);

/* ---------------- 格式化输出 ---------------- */

/*
 * 精简 printf（不依赖 libc 的 vfprintf）。
 * 替代：libc vsnprintf；裸机不链接 newlib 格式化引擎，避免拉入
 *       _svfprintf_r / _printf_i 等大体积代码。
 *   转换：%s %c %d %i %u %x %X %p %%
 *   标志：'-'（左对齐）、'0'（补零）
 *   宽度：十进制数字或 '*'；精度：'.数字' 或 '.*'（字符串截断、整数最小位数）
 *   长度：'l'（long / unsigned long）
 * 不支持浮点（%f/%g/%e），未知转换按 "%<字符>" 原样输出。
 *
 * 返回值同 C99：本应写入的字符数（不含结尾 '\0'），超长时截断。
 * cap 为 0 时不写 buf，仅返回长度；buf 非空且 cap>0 时总是以 '\0' 结尾。
 */
int str_vsnprintf(char *buf, uint32_t cap, const char *fmt, va_list ap);

/* str_vsnprintf 的可变参数版本；是宏 snprintf 的实际实现。 */
int str_snprintf(char *buf, uint32_t cap, const char *fmt, ...);

#ifdef __cplusplus
}
#endif

/*
 * str_sprintf - sprintf 的安全替代（宏实现）
 *
 * 标准 sprintf 没有容量参数，这里用 sizeof(buf) 推导缓冲区大小，再转发到
 * str_snprintf。仅适用于数组缓冲：若 buf 是指针，sizeof 得到的是指针大小，
 * 输出会被截断（不会越界）；指针缓冲请直接用 str_snprintf(buf, cap, ...)。
 */
#define str_sprintf(buf, ...) \
    str_snprintf((buf), (uint32_t)sizeof(buf), __VA_ARGS__)

/*
 * 标准库同名接口重定向（默认开启）
 *
 * 实现名为 str_vsnprintf / str_snprintf / str_dup；业务代码统一写标准库
 * 名字，由下面的宏重定向到工程实现，避免链接 newlib 的格式化引擎和
 * libc malloc：
 *   vsnprintf  → str_vsnprintf
 *   snprintf   → str_snprintf
 *   sprintf    → str_sprintf（sizeof 推导容量，仅数组安全）
 *   strdup     → str_dup（内存由 ros_mem_malloc 分配，必须 ros_mem_free）
 *
 * 需要保留标准库名字时，在包含本头文件前定义 STRINGS_NO_LIBC_REDIRECT。
 * <stdio.h>/<string.h>/<stdlib.h> 已在文件顶部包含，后续重复包含会被
 * 头文件保护宏跳过，不会与这些宏产生声明冲突。
 */
#ifndef STRINGS_NO_LIBC_REDIRECT
#define vsnprintf str_vsnprintf
#define snprintf  str_snprintf
#define sprintf   str_sprintf
#define strdup    str_dup
#endif

#endif /* STRINGS_H */
