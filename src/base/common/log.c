#include "log.h"
#include "common.h"

#include <stdarg.h>
#include <stdio.h>

/* 全局运行期日志等级，默认 INFO */
int g_log_level = LOG_LEVEL;

/* 单行日志缓冲（含格式展开结果与 CRLF） */
#define LOG_LINE_MAX 192U

/* 每行最多 16 字节 */
#define LOG_HEX_PER_LINE 16U

/*
 * 格式化一条日志并输出（LOG_* 宏的最终落点）。
 * 先格式化到栈上 line，按 str_vsnprintf 的 C99 语义判断是否截断，再交给
 * ros_puts 一次性写出（换行由 ros_puts 追加，格式串不要自带换行）。
 * 参数：fmt 为 printf 风格格式串，NULL 时直接返回；变参按格式消费。
 * 无返回值；n<0（格式化失败）直接返回，超长则输出截断后的内容。
 * 使用局部缓冲，函数本身可重入；ros_puts 的线程/中断安全由平台实现决定，
 * ISR 中调用可能阻塞，建议只做轻量输出。
 */
void log_printf(const char *fmt, ...)
{
    char line[LOG_LINE_MAX];
    va_list ap;
    int n;

    if (fmt == NULL) {
        return;
    }
    va_start(ap, fmt);
    n = str_vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    if (n < 0) {
        return;
    }
    if ((size_t)n >= sizeof(line)) {
        n = (int)sizeof(line) - 1;      /* 超长：已按缓冲上限截断 */
    }
    line[n] = '\0';
    (void)ros_puts(line);               /* ros_puts 内部追加换行 */
}

/* 等级数值 -> 单字符前缀 */
/*
 * 日志等级数值映射为单字符前缀（D/I/W/E/F）。
 * 未知等级返回 '?'，保证转储行前缀始终可读。
 */
static char log_level_char(int level)
{
    switch (level) {
    case LOG_LEVEL_DEBUG:
        return 'D';
    case LOG_LEVEL_INFO:
        return 'I';
    case LOG_LEVEL_WARN:
        return 'W';
    case LOG_LEVEL_ERROR:
        return 'E';
    case LOG_LEVEL_FATAL:
        return 'F';
    default:
        return '?';
    }
}

/*
 * 十六进制转储：每行最多 LOG_HEX_PER_LINE 字节，行首为 [等级][tag] 偏移:。
 * 参数：level 仅用于前缀字符（等级过滤由 LOG_HEXDUMP 宏完成）；tag 可为
 * NULL（显示 "-"）；data 为 NULL 或 len 为 0 时直接返回。
 * 每行先拼进 160 字节局部缓冲再一次性写出，减少逐段输出被其他日志打断；
 * 缓冲将满时停止追加本行剩余字节并输出已拼好的部分，不会越界。
 * 不分配内存；单行输出本身不是原子的，跨任务仍可能交错。
 */
void log_hexdump(int level, const char *tag, const void *data, uint32_t len)
{
    const uint8_t *p = (const uint8_t *)data;
    char line[160];
    uint32_t offset;

    if (p == NULL || len == 0U) {
        return;
    }

    /* 整行拼到本地缓冲后一次性输出，避免逐段 ros_printf 被其他日志打断 */
    for (offset = 0U; offset < len; offset += LOG_HEX_PER_LINE) {
        int off = str_printf(line, sizeof(line), "[%c][%s] %04lX:",
                           log_level_char(level), (tag != NULL) ? tag : "-",
                           (unsigned long)offset);
        uint32_t i;

        if (off < 0) {
            off = 0;
        }
        if ((size_t)off >= sizeof(line)) {
            off = (int)sizeof(line) - 1;
        }
        for (i = 0U; i < LOG_HEX_PER_LINE && (offset + i) < len; i++) {
            int n = str_printf(&line[off], (uint32_t)(sizeof(line) - (size_t)off),
                             " %02X", (unsigned)p[offset + i]);

            if (n < 0 || (size_t)n >= sizeof(line) - (size_t)off) {
                break;   /* 缓冲将满，停止追加本行剩余字节 */
            }
            off += n;
        }
        if ((size_t)off + 2U < sizeof(line)) {
            line[off++] = '\r';
            line[off++] = '\n';
            line[off] = '\0';
        }
        ros_printf("%s", line);
    }
}
