/*
 * json_num.c - JSON/物模型数值文本解析
 */

#include "json_num.h"

#include <string.h>

bool json_parse_int64(const char *s, bool *neg, uint64_t *mag)
{
    const char *p = s;
    const char *end;
    uint64_t v = 0U;
    bool minus = false;

    if (s == NULL || neg == NULL || mag == NULL) {
        return false;
    }
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') {
        p++;
    }
    end = p + strlen(p);
    while (end > p &&
           (end[-1] == ' ' || end[-1] == '\t' ||
            end[-1] == '\r' || end[-1] == '\n')) {
        end--;
    }
    if (p >= end) {
        return false;
    }

    /* 寄存器类型前缀只表示类型，这里忽略 */
    if (*p == 'H' || *p == 'h' || *p == 'I' || *p == 'i' ||
        *p == 'C' || *p == 'c' || *p == 'D' || *p == 'd') {
        p++;
        if (p >= end) {
            return false;
        }
    }
    if (*p == '-' || *p == '+') {
        minus = (*p == '-');
        p++;
        if (p >= end) {
            return false;
        }
    }
    if ((end - p) >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        if (minus) {
            return false;               /* 十六进制不接受符号 */
        }
        p += 2;
        if (p >= end) {
            return false;
        }
        while (p < end) {
            char c = *p++;
            uint32_t d;

            if (c >= '0' && c <= '9') {
                d = (uint32_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (uint32_t)(c - 'a') + 10U;
            } else if (c >= 'A' && c <= 'F') {
                d = (uint32_t)(c - 'A') + 10U;
            } else {
                return false;
            }
            /* 等价于 (UINT64_MAX - d) / 16：d <= 15 时上界恒为 2^60-1 */
            if (v > (UINT64_MAX >> 4)) {
                return false;
            }
            v = (v << 4) + d;
        }
    } else {
        while (p < end) {
            uint32_t d;

            if (*p < '0' || *p > '9') {
                return false;
            }
            d = (uint32_t)(*p++ - '0');
            /* 常量除法在编译期求值，避免 64 位除法辅助函数 */
            if (v > (UINT64_MAX / 10U) ||
                (v == (UINT64_MAX / 10U) && d > (UINT64_MAX % 10U))) {
                return false;
            }
            v = v * 10U + d;
        }
    }
    *neg = minus;
    *mag = v;
    return true;
}
