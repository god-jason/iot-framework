/*
 * strconv_test.c - 字符串与标量互转测试
 */

#include "test.h"
#include "strconv.h"

#include <math.h>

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
    TF_CHECK(strconv_to_bool("true", &b) && b);
    TF_CHECK(strconv_to_bool("ON", &b) && b);
    TF_CHECK(strconv_to_bool("0", &b) && !b);
    TF_CHECK(!strconv_to_bool("maybe", &b));
    tf_end();

    tf_begin("strconv/解析整数");
    TF_CHECK(strconv_to_int("-123456", &i) && i == -123456);
    TF_CHECK(!strconv_to_int("1.5", &i));
    TF_CHECK(!strconv_to_int(" 1", &i));
    TF_CHECK(strconv_to_uint("4294967295", &u) && u == 4294967295U);
    TF_CHECK(!strconv_to_uint("-1", &u));
    TF_CHECK(strconv_to_int64("-9223372036854775808", &i64) &&
             i64 == INT64_MIN);
    TF_CHECK(!strconv_to_int64("9223372036854775808", &i64));
    TF_CHECK(strconv_to_uint64("18446744073709551615", &u64) &&
             u64 == UINT64_MAX);
    TF_CHECK(!strconv_to_uint64("-1", &u64));
    TF_CHECK(!strconv_to_uint64(" 1", &u64));
    tf_end();

    tf_begin("strconv/宽松整数文本");
    {
        bool neg = false;
        uint64_t mag = 0U;

        TF_CHECK(strconv_parse_int64("123", &neg, &mag) && !neg && mag == 123U);
        TF_CHECK(strconv_parse_int64(" -12 ", &neg, &mag) && neg && mag == 12U);
        TF_CHECK(strconv_parse_int64("0x7B", &neg, &mag) && !neg && mag == 123U);
        TF_CHECK(strconv_parse_int64("H0012", &neg, &mag) && !neg && mag == 12U);
        TF_CHECK(strconv_parse_int64("I3", &neg, &mag) && !neg && mag == 3U);
        TF_CHECK(strconv_parse_int64("+7", &neg, &mag) && !neg && mag == 7U);
        TF_CHECK(!strconv_parse_int64("-0x10", &neg, &mag));
        TF_CHECK(!strconv_parse_int64("0x", &neg, &mag));
        TF_CHECK(!strconv_parse_int64("12abc", &neg, &mag));
        TF_CHECK(!strconv_parse_int64("H", &neg, &mag));
        TF_CHECK(!strconv_parse_int64("", &neg, &mag));
        TF_CHECK(!strconv_parse_int64(NULL, &neg, &mag));
    }
    tf_end();

    tf_begin("strconv/解析浮点");
    TF_CHECK(strconv_to_float("3.5", &f) && f > 3.49f && f < 3.51f);
    TF_CHECK(strconv_to_float("-1.5", &f) && f > -1.51f && f < -1.49f);
    TF_CHECK(strconv_to_float("1e3", &f) && f > 999.9f && f < 1000.1f);
    TF_CHECK(strconv_to_float(".5", &f) && f > 0.49f && f < 0.51f);
    TF_CHECK(strconv_to_float("1.", &f) && f > 0.99f && f < 1.01f);
    TF_CHECK(!strconv_to_float("1.5x", &f));
    TF_CHECK(!strconv_to_float("1e39", &f));
    TF_CHECK(!strconv_to_float(NULL, &f));
    TF_CHECK(strconv_to_double("1.5e-3", &d) && d > 0.0014 && d < 0.0016);
    TF_CHECK(!strconv_to_double("1.2.3", &d));
    TF_CHECK(!strconv_to_double("1e-999", &d));
    tf_end();

    tf_begin("strconv/格式化");
    TF_CHECK_INT(strconv_from_bool(buf, sizeof(buf), true), 4);
    TF_CHECK_STR(buf, "true");
    TF_CHECK_INT(strconv_from_int(buf, sizeof(buf), -123), 4);
    TF_CHECK_STR(buf, "-123");
    TF_CHECK_INT(strconv_from_uint(buf, sizeof(buf), 4000000000U), 10);
    TF_CHECK_STR(buf, "4000000000");
    TF_CHECK_INT(strconv_from_int64(buf, sizeof(buf), INT64_MIN), 20);
    TF_CHECK_STR(buf, "-9223372036854775808");
    TF_CHECK_INT(strconv_from_uint64(buf, sizeof(buf), UINT64_MAX), 20);
    TF_CHECK_STR(buf, "18446744073709551615");
    TF_CHECK_INT(strconv_from_double(buf, sizeof(buf), 36.5), 4);
    TF_CHECK_STR(buf, "36.5");
    TF_CHECK_INT(strconv_from_double(buf, sizeof(buf), -0.125), 6);
    TF_CHECK_STR(buf, "-0.125");
    TF_CHECK_INT(strconv_from_double(buf, sizeof(buf), (double)INFINITY), -1);
    TF_CHECK_INT(strconv_from_int(buf, 3U, 1234), -1);   /* 空间不足 */
    tf_end();
}
