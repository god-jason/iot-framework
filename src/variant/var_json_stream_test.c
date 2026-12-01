/*
 * var_json_stream_test.c - 流式 JSON 接口测试
 *
 * 用一对内存 stream_t（读一次性喂入、写追加到缓冲）验证：
 *   流式输出与 var_to_json 文本一致、流式解析往返、标量、不完整/空流。
 */

#include "test.h"
#include "var_json.h"
#include "var_json_stream.h"

#include <string.h>

typedef struct {
    const char *in;
    uint32_t    in_pos;
    uint32_t    in_len;
    char        out[512];
    uint32_t    out_len;
} memio_t;

static int memio_read(stream_t *io, void *buf, uint32_t len,
                      uint32_t timeout_ms)
{
    memio_t *m = (memio_t *)io->user;
    uint32_t n = 0U;

    (void)timeout_ms;

    while (n < len && m->in_pos < m->in_len) {
        ((char *)buf)[n++] = m->in[m->in_pos++];
    }
    return (n > 0U) ? (int)n : -1;          /* 读完：-1 = EOF */
}

static int memio_write(stream_t *io, const void *buf, uint32_t len)
{
    memio_t *m = (memio_t *)io->user;

    if (m->out_len + len > sizeof(m->out)) {
        return -1;
    }
    memcpy(m->out + m->out_len, buf, len);
    m->out_len += len;
    return (int)len;
}

void ut_var_json_stream(void)
{
    memio_t m;
    stream_t io;
    var_t obj;
    var_t got;
    char sbuf[128];
    char *text;
    int n;

    tf_begin("var_json/流式");

    var_init(&obj);
    TF_CHECK(var_object_new(&obj) != NULL);
    TF_CHECK(var_object_put_int32(&obj, "a", 1));
    TF_CHECK(var_object_put_str(&obj, "b", "x"));

    memset(&m, 0, sizeof(m));
    io.read = memio_read;
    io.write = memio_write;
    io.close = NULL;
    io.user = &m;

    /* 流式输出与整串输出逐字节一致 */
    n = var_to_json_stream(&obj, &io);
    TF_CHECK(n > 0);
    TF_CHECK_INT((int)m.out_len, n);
    text = var_to_json(&obj);
    TF_CHECK(text != NULL);
    TF_CHECK(memcmp(m.out, text, (size_t)n) == 0);
    var_free_json(text);

    /* 同一段文本回流式解析：结构与文本一致 */
    m.in = m.out;
    m.in_len = m.out_len;
    m.in_pos = 0U;
    var_init(&got);
    TF_CHECK(var_from_json_stream(&io, &got, sbuf, sizeof(sbuf)));
    text = var_to_json(&got);
    TF_CHECK(text != NULL);
    TF_CHECK_STR(text, m.out);
    var_free_json(text);
    var_free(&got);
    var_free(&obj);

    /* 标量：前后空白应被忽略 */
    m.in = " 42 ";
    m.in_len = 4U;
    m.in_pos = 0U;
    var_init(&got);
    TF_CHECK(var_from_json_stream(&io, &got, sbuf, sizeof(sbuf)));
    TF_CHECK_INT(got.type, VAR_INT32);
    TF_CHECK_INT(got.value.i32, 42);
    var_free(&got);

    /* 不完整对象 -> 失败 */
    m.in = "{\"a\":1";
    m.in_len = 6U;
    m.in_pos = 0U;
    var_init(&got);
    TF_CHECK(!var_from_json_stream(&io, &got, sbuf, sizeof(sbuf)));

    /* 空流 -> 失败 */
    m.in = "";
    m.in_len = 0U;
    m.in_pos = 0U;
    TF_CHECK(!var_from_json_stream(&io, &got, sbuf, sizeof(sbuf)));

    tf_end();
}
