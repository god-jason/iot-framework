/*
 * stream_test.c - 字节流核心（stream.h inline + stream.c 辅助）测试
 *
 * 用 string_stream 当后端，验证：
 *   - 空指针 / 缺回调时的返回值约定；
 *   - 读写转发、puts/printf/putchar/println 的输出拼接；
 *   - getchar/gets 的行读取（CR/LF 处理）；
 *   - scanf 的 %d %u %x %s %c 解析；
 *   - stream_printf 超过 STREAM_PRINT_MAX 时的截断行为。
 */

#include "test.h"
#include "stream.h"
#include "string_stream.h"

#include <string.h>

/* 只实现 read 的流：用于验证 write/close 缺回调时的约定 */
static int ro_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    (void)s;
    (void)buf;
    (void)len;
    (void)timeout_ms;
    return -1;                              /* 永远 EOF */
}

static stream_t s_ro = { .read = ro_read };

void ut_stream(void)
{
    char buf[64];
    char line[32];
    string_stream_t ss;
    stream_t *io;
    int a;
    unsigned u;
    char word[16];
    char ch;
    int n;

    tf_begin("stream/基本读写");

    /* ---------- 空指针与缺回调 ---------- */
    TF_CHECK_INT(stream_read(NULL, buf, sizeof(buf), 0U), -1);
    TF_CHECK_INT(stream_write(NULL, buf, 1U), -1);
    TF_CHECK_INT(stream_puts(NULL, "x"), -1);
    TF_CHECK_INT(stream_puts(&s_ro, NULL), -1);
    TF_CHECK_INT(stream_close(NULL), -1);

    TF_CHECK_INT(stream_write(&s_ro, "x", 1U), -1);      /* 没有 write 回调 */
    TF_CHECK_INT(stream_close(&s_ro), 0);                /* 没有 close：视为无需关闭 */
    TF_CHECK_INT(stream_read(&s_ro, buf, sizeof(buf), 0U), -1);

    /* ---------- 写：puts / printf / putchar / println ---------- */
    TF_CHECK_INT(string_stream_open_write(&ss, buf, sizeof(buf)), 0);
    io = (stream_t *)&ss;
    TF_CHECK_INT(stream_puts(io, "ab"), 2);
    TF_CHECK_INT(stream_printf(io, "%d", 12), 2);
    TF_CHECK_INT(stream_putchar(io, '-'), 1);
    TF_CHECK_INT(stream_println(io, "cd"), 3);           /* "cd" + '\n' */
    TF_CHECK_STR(string_stream_data(&ss), "ab12-cd\n");
    TF_CHECK_INT((int)string_stream_len(&ss), 8);

    /* ---------- 读：read / getchar / gets ---------- */
    string_stream_rewind(&ss);
    TF_CHECK_INT(stream_read(io, buf, 2U, 0U), 2);
    TF_CHECK(buf[0] == 'a' && buf[1] == 'b');
    TF_CHECK_INT(stream_getchar(io), '1');
    TF_CHECK_INT(stream_gets(io, line, sizeof(line)), 4);   /* "2-cd\n" -> "2-cd" */
    TF_CHECK_STR(line, "2-cd");
    TF_CHECK_INT(stream_gets(io, line, sizeof(line)), -1);  /* 已到 EOF */

    /* ---------- scanf ---------- */
    TF_CHECK_INT(string_stream_open_write(&ss, buf, sizeof(buf)), 0);
    io = (stream_t *)&ss;
    TF_CHECK_INT(stream_puts(io, "12 word z 1f\n"), 13);
    string_stream_rewind(&ss);
    a = 0;
    u = 0U;
    ch = '\0';
    memset(word, 0, sizeof(word));
    TF_CHECK_INT(stream_scanf(io, "%d %s %c %x", &a, word, &ch, &u), 4);
    TF_CHECK_INT(a, 12);
    TF_CHECK_STR(word, "word");
    TF_CHECK_INT((int)ch, 'z');
    TF_CHECK_INT((int)u, 0x1f);

    /* ---------- printf 截断 ---------- */
    {
        string_stream_t big;
        char out[STREAM_PRINT_MAX + 8U];
        char payload[STREAM_PRINT_MAX + 40U];

        memset(payload, 'q', sizeof(payload));
        payload[sizeof(payload) - 1U] = '\0';
        TF_CHECK_INT(string_stream_open_write(&big, out, sizeof(out)), 0);
        n = stream_printf((stream_t *)&big, "%s", payload);
        TF_CHECK_INT(n, (int)STREAM_PRINT_MAX - 1);      /* 截断到缓冲上限-1 */
        TF_CHECK_INT((int)string_stream_len(&big), n);
    }

    tf_end();
}
