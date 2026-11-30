/*
 * string_stream_test.c - 内存字符串流测试
 *
 * 覆盖：写入/追加/容量边界、回读、EOF、只读绑定、复位。
 */

#include "test.h"
#include "string_stream.h"

#include <string.h>

void ut_string_stream(void)
{
    char buf[32];
    char rd[16];
    string_stream_t ss;
    stream_t *io;
    int n;

    tf_begin("stream/string");

    /* 写模式：printf + puts 追加，长度与内容 */
    TF_CHECK_INT(string_stream_open_write(&ss, buf, sizeof(buf)), 0);
    io = string_stream_io(&ss);
    TF_CHECK(io != NULL);
    TF_CHECK_INT(stream_puts(io, "hello"), 5);
    TF_CHECK_INT(stream_printf(io, " %d", 42), 3);
    TF_CHECK_INT((int)string_stream_len(&ss), 8);
    TF_CHECK_STR(string_stream_data(&ss), "hello 42");

    /* 回读：先读完，再 EOF */
    string_stream_rewind(&ss);
    n = stream_read(io, rd, sizeof(rd));
    TF_CHECK_INT(n, 8);
    TF_CHECK(memcmp(rd, "hello 42", 8U) == 0);
    TF_CHECK_INT(stream_read(io, rd, sizeof(rd)), -1);

    /* 容量边界：cap=5 只能放 4 字节（留 '\0'） */
    {
        string_stream_t s2;
        char small[5];

        TF_CHECK_INT(string_stream_open_write(&s2, small, sizeof(small)), 0);
        TF_CHECK_INT(stream_write(string_stream_io(&s2), "abcd", 4U), 4);
        TF_CHECK_INT(stream_write(string_stream_io(&s2), "e", 1U), -1);
        TF_CHECK_STR(string_stream_data(&s2), "abcd");
    }

    /* 非法参数 */
    TF_CHECK_INT(string_stream_open_write(NULL, buf, sizeof(buf)), -1);
    TF_CHECK_INT(string_stream_open_write(&ss, NULL, sizeof(buf)), -1);
    TF_CHECK_INT(string_stream_open_write(&ss, buf, 0U), -1);
    TF_CHECK_INT(string_stream_open(&ss, buf, 4U, 4U), -1);   /* 需要留 '\0' */

    /* 只读绑定：不可写、按长度读、末尾 EOF */
    TF_CHECK_INT(string_stream_open_read(&ss, "abc", 3U), 0);
    io = string_stream_io(&ss);
    TF_CHECK_INT(stream_write(io, "x", 1U), -1);              /* 只读 */
    TF_CHECK_INT(stream_read(io, rd, 2U), 2);
    TF_CHECK(memcmp(rd, "ab", 2U) == 0);
    TF_CHECK_INT(stream_read(io, rd, sizeof(rd)), 1);
    TF_CHECK_INT(stream_read(io, rd, sizeof(rd)), -1);
    string_stream_rewind(&ss);
    TF_CHECK_INT(stream_read(io, rd, sizeof(rd)), 3);

    /* 复位：写模式清空内容 */
    TF_CHECK_INT(string_stream_open_write(&ss, buf, sizeof(buf)), 0);
    io = string_stream_io(&ss);
    TF_CHECK_INT(stream_puts(io, "xyz"), 3);
    string_stream_reset(&ss);
    TF_CHECK_INT((int)string_stream_len(&ss), 0);
    TF_CHECK_STR(string_stream_data(&ss), "");

    string_stream_close(&ss);
    TF_CHECK(!string_stream_opened(&ss));

    tf_end();
}
