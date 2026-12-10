/*
 * strconv_test.c - 字符串与标量互转测试
 */

#include "test.h"
#include "common.h"

#include <limits.h>
#include <math.h>
#include <string.h>

/* 用例组：字符串与标量互转
 * 覆盖：布尔/整数/无符号/64 位/浮点的严格解析、宽松整数文本解析与格式化。
 * 断言意图：严格解析拒绝空白、溢出与多余字符；宽松解析支持符号、0x 前缀
 *   及 H/I 前缀；格式化返回值等于写入长度，空间不足返回 -1。 */
void ut_strconv(void)
{
    bool b = false;
    int32_t i = 0;
    uint32_t u = 0;
    int64_t i64 = 0;
    uint64_t u64 = 0;
    float f = 0.0f;
    double d = 0.0;
    char buf[32];

    tf_begin("strconv/解析布尔");
    TF_CHECK(libc_to_bool("true", &b) && b);
    TF_CHECK(libc_to_bool("ON", &b) && b);
    TF_CHECK(libc_to_bool("0", &b) && !b);
    TF_CHECK(!libc_to_bool("maybe", &b));
    tf_end();

    tf_begin("strconv/解析整数");
    TF_CHECK(libc_to_int("-123456", &i) && i == -123456);
    TF_CHECK(!libc_to_int("1.5", &i));
    TF_CHECK(!libc_to_int(" 1", &i));
    TF_CHECK(libc_to_uint("4294967295", &u) && u == 4294967295U);
    TF_CHECK(!libc_to_uint("-1", &u));
    TF_CHECK(libc_to_int64("-9223372036854775808", &i64) &&
             i64 == INT64_MIN);
    TF_CHECK(!libc_to_int64("9223372036854775808", &i64));
    TF_CHECK(libc_to_uint64("18446744073709551615", &u64) &&
             u64 == UINT64_MAX);
    TF_CHECK(!libc_to_uint64("-1", &u64));
    TF_CHECK(!libc_to_uint64(" 1", &u64));
    tf_end();

    tf_begin("strconv/宽松整数文本");
    {
        bool neg = false;
        uint64_t mag = 0U;

        TF_CHECK(libc_parse_int64("123", &neg, &mag) && !neg && mag == 123U);
        TF_CHECK(libc_parse_int64(" -12 ", &neg, &mag) && neg && mag == 12U);
        TF_CHECK(libc_parse_int64("0x7B", &neg, &mag) && !neg && mag == 123U);
        TF_CHECK(libc_parse_int64("H0012", &neg, &mag) && !neg && mag == 12U);
        TF_CHECK(libc_parse_int64("I3", &neg, &mag) && !neg && mag == 3U);
        TF_CHECK(libc_parse_int64("+7", &neg, &mag) && !neg && mag == 7U);
        TF_CHECK(!libc_parse_int64("-0x10", &neg, &mag));
        TF_CHECK(!libc_parse_int64("0x", &neg, &mag));
        TF_CHECK(!libc_parse_int64("12abc", &neg, &mag));
        TF_CHECK(!libc_parse_int64("H", &neg, &mag));
        TF_CHECK(!libc_parse_int64("", &neg, &mag));
        TF_CHECK(!libc_parse_int64(NULL, &neg, &mag));
    }
    tf_end();

    tf_begin("strconv/扫描整数前缀");
    {
        const char *end = NULL;

        TF_CHECK(libc_scan_int(" -42abc", &end, 10U, &i) && i == -42 &&
                 *end == 'a');
        TF_CHECK(libc_scan_int("0x1F", &end, 0U, &i) && i == 31 && *end == '\0');
        TF_CHECK(libc_scan_int("ff", &end, 16U, &i) && i == 255 &&
                 *end == '\0');
        TF_CHECK(!libc_scan_int("2147483648", NULL, 10U, &i));
        TF_CHECK(!libc_scan_int("xyz", NULL, 10U, &i));
        TF_CHECK(!libc_scan_int(NULL, NULL, 10U, &i));
        TF_CHECK(libc_scan_uint("0x1F2", &end, 0U, &u) && u == 498U &&
                 *end == '\0');
        TF_CHECK(libc_scan_uint("010", &end, 0U, &u) && u == 8U);
        TF_CHECK(libc_scan_uint("0x10", &end, 10U, &u) && u == 0U &&
                 *end == 'x');
        TF_CHECK(!libc_scan_uint("-1", NULL, 10U, &u));
        TF_CHECK(!libc_scan_uint("4294967296", NULL, 10U, &u));
        TF_CHECK(!libc_scan_uint(NULL, NULL, 10U, &u));
    }
    tf_end();

    tf_begin("strconv/libc 兼容接口");
    {
        char *end = NULL;
        char ib[16];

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
    }
    tf_end();

    tf_begin("strconv/解析浮点");
    TF_CHECK(libc_to_float("3.5", &f) && f > 3.49f && f < 3.51f);
    TF_CHECK(libc_to_float("-1.5", &f) && f > -1.51f && f < -1.49f);
    TF_CHECK(libc_to_float("1e3", &f) && f > 999.9f && f < 1000.1f);
    TF_CHECK(libc_to_float(".5", &f) && f > 0.49f && f < 0.51f);
    TF_CHECK(libc_to_float("1.", &f) && f > 0.99f && f < 1.01f);
    TF_CHECK(!libc_to_float("1.5x", &f));
    TF_CHECK(!libc_to_float("1e39", &f));
    TF_CHECK(!libc_to_float(NULL, &f));
    TF_CHECK(libc_to_double("1.5e-3", &d) && d > 0.0014 && d < 0.0016);
    TF_CHECK(!libc_to_double("1.2.3", &d));
    TF_CHECK(!libc_to_double("1e-999", &d));
    tf_end();

    tf_begin("strconv/格式化");
    TF_CHECK_INT(libc_from_bool(buf, sizeof(buf), true), 4);
    TF_CHECK_STR(buf, "true");
    TF_CHECK_INT(libc_from_int(buf, sizeof(buf), -123), 4);
    TF_CHECK_STR(buf, "-123");
    TF_CHECK_INT(libc_from_uint(buf, sizeof(buf), 4000000000U), 10);
    TF_CHECK_STR(buf, "4000000000");
    TF_CHECK_INT(libc_from_int64(buf, sizeof(buf), INT64_MIN), 20);
    TF_CHECK_STR(buf, "-9223372036854775808");
    TF_CHECK_INT(libc_from_uint64(buf, sizeof(buf), UINT64_MAX), 20);
    TF_CHECK_STR(buf, "18446744073709551615");
    TF_CHECK_INT(libc_from_double(buf, sizeof(buf), 36.5), 4);
    TF_CHECK_STR(buf, "36.5");
    TF_CHECK_INT(libc_from_double(buf, sizeof(buf), -0.125), 6);
    TF_CHECK_STR(buf, "-0.125");
    TF_CHECK_INT(libc_from_double(buf, sizeof(buf), (double)INFINITY), -1);
    TF_CHECK_INT(libc_from_int(buf, 3U, 1234), -1);   /* 空间不足 */
    tf_end();
}
