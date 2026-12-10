/*
 * strings_test.c - 通用字符串处理回归测试
 */

#include "test.h"
#include "ros.h"
#include "common.h"

void ut_strings(void)
{
    char buf[32];
    char line[] = "  ab\t\r\n";

    tf_begin("strings/通用字符串处理");

    /* 大小写不敏感比较（C 库接口） */
    TF_CHECK(strcasecmp("On", "oN") == 0);
    TF_CHECK(strcasecmp("on", "off") != 0);
    TF_CHECK(strncasecmp("ABCd", "abcd", 4U) == 0);
    TF_CHECK(strncasecmp("AB", "ab", 2U) == 0);
    TF_CHECK(strncasecmp("ABC", "abd", 3U) != 0);

    /* 前缀判断 */
    TF_CHECK(str_starts_with("http://x", "http://"));
    TF_CHECK(!str_starts_with("http://x", "https://"));

    /* 安全拷贝（strlcpy 截断且保证 '\0'，返回源串长度） */
    memset(buf, 0x5A, sizeof(buf));
    TF_CHECK_INT(strlcpy(buf, "abcdefghij", 8U), 10);
    TF_CHECK(strcmp(buf, "abcdefg") == 0);

    /* 裁剪 */
    TF_CHECK_INT((int)str_trim(line), 2);
    TF_CHECK(strcmp(line, "ab") == 0);
    line[0] = ' ';
    line[1] = ' ';
    line[2] = '\0';
    TF_CHECK_INT((int)str_trim(line), 0);
    TF_CHECK(strcmp(buf, "abcdefg") == 0);      /* buf 不受影响 */
    TF_CHECK_INT(strlcpy(buf, "", sizeof(buf)), 0);
    TF_CHECK(buf[0] == '\0');

    /* 大小写转换 */
    TF_CHECK_INT(str_upper_char('q'), 'Q');
    TF_CHECK_INT(str_lower_char('Q'), 'q');
    TF_CHECK_INT(str_upper_char('1'), '1');

    /* 跳过空白 */
    TF_CHECK(strcmp(str_skip_ws("  \tab"), "ab") == 0);
    TF_CHECK(str_skip_ws(NULL) == NULL);

    /* 数字/布尔解析已移至 strconv 模块（见 strconv_test.c） */

    /* 堆复制（调用方负责释放） */
    {
        char *dup = strdup("hello");

        TF_CHECK(dup != NULL);
        if (dup != NULL) {
            TF_CHECK(strcmp(dup, "hello") == 0);
            free(dup);
        }
        TF_CHECK(strdup(NULL) == NULL);
    }

    /* 格式化输出 */
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%d %u %x %X",
                            -42, 42U, 0xbeefU, 0xbeefU), 16);
    TF_CHECK(strcmp(buf, "-42 42 beef BEEF") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%04lX", 0x2aUL), 4);
    TF_CHECK(strcmp(buf, "002A") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%-5s|", "ab"), 6);
    TF_CHECK(strcmp(buf, "ab   |") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%02u", 7U), 2);
    TF_CHECK(strcmp(buf, "07") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%.*s", 3, "abcdef"), 3);
    TF_CHECK(strcmp(buf, "abc") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%.3d", 7), 3);
    TF_CHECK(strcmp(buf, "007") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%ld", -1234567890L), 11);
    TF_CHECK(strcmp(buf, "-1234567890") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%p", (void *)0x1234), 6);
    TF_CHECK(strcmp(buf, "0x1234") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%c%%", 'A'), 2);
    TF_CHECK(strcmp(buf, "A%") == 0);
    TF_CHECK_INT(strlcpy(buf, (char *)NULL, sizeof(buf)), 0);
    TF_CHECK(buf[0] == '\0');
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%*s", -5, "ab"), 5);
    TF_CHECK(strcmp(buf, "ab   ") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), "%q"), 2);   /* 未知转换原样输出 */
    TF_CHECK(strcmp(buf, "%q") == 0);
    TF_CHECK_INT(snprintf(buf, sizeof(buf), ""), 0);
    TF_CHECK(buf[0] == '\0');

    /* 截断与 cap=0（C99 返回值语义） */
    {
        char small[5];
        int n = strlcpy(small, "abcdefgh", sizeof(small));

        TF_CHECK_INT(n, 8);
        TF_CHECK(strcmp(small, "abcd") == 0);
        TF_CHECK_INT(snprintf(NULL, 0U, "%d", 1234), 4);
        TF_CHECK_INT(strlcpy(small, "xyz", 0U), 3);
    }

    tf_end();
}
