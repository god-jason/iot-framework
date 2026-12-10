/*
 * strconv_test.c - libc 数值转换接口测试
 */

#include "test.h"
#include "common.h"

#include <limits.h>
#include <string.h>

/* 用例组：libc 兼容接口
 * 断言意图：strto 系列与 ato 系列与 C 标准语义一致（进制前缀、符号、溢出），
 *   itoa/utoa 按指定进制输出。 */
void ut_strconv(void)
{
    char *end = NULL;
    char ib[16];

    tf_begin("strconv/libc 兼容接口");
    TF_CHECK_INT(atoi("-42xyz"), -42);
    TF_CHECK_INT((int)atol("123"), 123);
    TF_CHECK_INT((int)atoll("-9"), -9);
    TF_CHECK(atof("1.25") > 1.24 && atof("1.25") < 1.26);
    TF_CHECK(strtol("0x1f", &end, 0) == 31 && *end == '\0');
    TF_CHECK(strtol("  -101", &end, 2) == -5 && *end == '\0');
    TF_CHECK(strtoul("-1", NULL, 10) == ULONG_MAX);
    TF_CHECK(strtoll("-9223372036854775808", NULL, 10) == LLONG_MIN);
    TF_CHECK(strtoull("18446744073709551615", NULL, 10) == ULLONG_MAX);
    TF_CHECK(strtod("1.5xyz", &end) > 1.49 &&
             strtod("1.5xyz", &end) < 1.51 && *end == 'x');
    TF_CHECK(strtof("2.5", NULL) > 2.49f && strtof("2.5", NULL) < 2.51f);
    TF_CHECK(itoa(255, ib, 16) == ib && strcmp(ib, "ff") == 0);
    TF_CHECK(itoa(-42, ib, 10) == ib && strcmp(ib, "-42") == 0);
    TF_CHECK(utoa(255U, ib, 16) == ib && strcmp(ib, "ff") == 0);
    tf_end();
}
