/*
 * json_in_test.c - json_in 流式 JSON 反序列化单元测试
 *
 * 覆盖：输入回调（对象/数组/成员/元素/标量）、增量读取、Unicode、
 *       错误语法、reset 复用、EOF 收尾与缓冲上限。
 */

#include "test.h"
#include "json_in.h"
#include "strings.h"

#include <string.h>

/* ============================== 测试用流 ============================== */

typedef struct {
    const char *p;
    uint32_t    len;
    uint32_t    off;
    bool        eof;
} str_in_t;

static int str_read(stream_t *st, void *buf, uint32_t len, uint32_t timeout)
{
    str_in_t *m = (str_in_t *)st->user;

    (void)timeout;
    if (len == 0U) {
        return 0;
    }
    if (m->off >= m->len) {
        return m->eof ? -1 : 0;
    }
    *(uint8_t *)buf = (uint8_t)m->p[m->off++];
    return 1;
}

/* ============================== 输入回调 ============================== */

typedef struct {
    char     log[256];
    uint32_t loglen;
    char     keys[64];
    uint32_t keylen;
    char     last_str[64];
    char     last_raw[32];
    double   last_num;
    uint32_t items;
} in_ctx_t;

static void log_add(in_ctx_t *c, char ch)
{
    if (c->loglen + 1U < sizeof(c->log)) {
        c->log[c->loglen++] = ch;
        c->log[c->loglen] = '\0';
    }
}

static void log_key(in_ctx_t *c, const char *key)
{
    size_t n = strlen(key);

    if (c->keylen + n + 1U < sizeof(c->keys)) {
        memcpy(&c->keys[c->keylen], key, n);
        c->keylen += (uint32_t)n;
        c->keys[c->keylen++] = ',';
        c->keys[c->keylen] = '\0';
    }
}

static void on_object(void *ctx)        { log_add((in_ctx_t *)ctx, '{'); }
static void on_object_end(void *ctx)    { log_add((in_ctx_t *)ctx, '}'); }
static void on_array(void *ctx)         { log_add((in_ctx_t *)ctx, '['); }
static void on_array_end(void *ctx)     { log_add((in_ctx_t *)ctx, ']'); }

static void on_member(void *ctx, const char *key)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'k');
    log_key(c, key);
}

static void on_item(void *ctx, uint32_t index)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'i');
    c->items++;
    (void)index;
}

static void on_string(void *ctx, const char *str)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 's');
    str_copy(c->last_str, sizeof(c->last_str), str);
}

static void on_number(void *ctx, const char *raw, double value)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'n');
    str_copy(c->last_raw, sizeof(c->last_raw), raw);
    c->last_num = value;
}

static void on_boolean(void *ctx, bool value)
{
    log_add((in_ctx_t *)ctx, value ? 't' : 'f');
}

static void on_null(void *ctx) { log_add((in_ctx_t *)ctx, 'z'); }

static const json_in_cb_t s_cb = {
    on_object, on_object_end, on_array, on_array_end,
    on_member, on_item, on_string, on_number, on_boolean, on_null
};

static void ctx_reset(in_ctx_t *c)
{
    memset(c, 0, sizeof(*c));
}

/* ============================== 用例 ============================== */

static void test_in_basic(void)
{
    static const char doc[] = "{\"a\":1,\"b\":[true,null,\"x\"],"
                              "\"c\":{\"d\":-2.5}}";
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[64];

    tf_begin("json_in/回调");
    memset(&m, 0, sizeof(m));
    m.p = doc;
    m.len = (uint32_t)strlen(doc);
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "{knk[itizis]k{kn}}");
    TF_CHECK_STR(ctx.keys, "a,b,c,d,");
    TF_CHECK_STR(ctx.last_str, "x");
    TF_CHECK_STR(ctx.last_raw, "-2.5");
    TF_CHECK_NEAR(ctx.last_num, -2.5, 1e-9);
    TF_CHECK_INT((int)ctx.items, 3);
    tf_end();
}

static void test_in_incremental(void)
{
    static const char doc[] = "{\"a\":123}";
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[32];

    tf_begin("json_in/增量读取");
    memset(&m, 0, sizeof(m));
    m.p = doc;
    m.len = 5U;                 /* "{\"a\":" */
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_MORE);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_NONE);

    m.len = (uint32_t)strlen(doc);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_INT((int)ctx.last_num, 123);
    tf_end();
}

static void test_in_unicode(void)
{
    static const char doc[] = "{\"u\":\"\\u4e2d\\u6587\\n\"}";
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[32];

    tf_begin("json_in/转义与 Unicode");
    memset(&m, 0, sizeof(m));
    m.p = doc;
    m.len = (uint32_t)strlen(doc);
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_STR(ctx.last_str, "\xE4\xB8\xAD\xE6\x96\x87\n");
    tf_end();
}

static void test_in_errors(void)
{
    static const char bad1[] = "{\"a\":}";
    static const char bad2[] = "[1,]";
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[8];
    char deep[40];
    int i;

    tf_begin("json_in/错误");
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    memset(&m, 0, sizeof(m));
    m.p = bad1;
    m.len = (uint32_t)strlen(bad1);
    TF_CHECK_INT(json_in_init(&in, &io, NULL, NULL,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_ERROR);

    memset(&m, 0, sizeof(m));
    m.p = bad2;
    m.len = (uint32_t)strlen(bad2);
    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_ERROR);

    /* 键超长（strbuf 8 字节，键 9 字符） */
    memset(&m, 0, sizeof(m));
    m.p = "{\"123456789\":1}";
    m.len = (uint32_t)strlen(m.p);
    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_ERROR);

    /* 嵌套超过上限 */
    memset(deep, 0, sizeof(deep));
    for (i = 0; i < 20; i++) {
        deep[i] = '[';
    }
    memset(&m, 0, sizeof(m));
    m.p = deep;
    m.len = 20U;
    TF_CHECK_INT(json_in_init(&in, &io, NULL, NULL,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_ERROR);

    TF_CHECK_INT(json_in_init(NULL, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_ERR_PARAM);
    tf_end();
}

static void test_in_reset_and_eof(void)
{
    static const char docs[] = "{} {\"n\":42}";
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[32];

    tf_begin("json_in/reset 与 EOF 收尾");
    memset(&m, 0, sizeof(m));
    m.p = docs;
    m.len = (uint32_t)strlen(docs);
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "{}");

    json_in_reset(&in);
    ctx_reset(&ctx);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "{kn}");
    TF_CHECK_INT((int)ctx.last_num, 42);

    /* 顶层数字 + EOF（流关闭）自动收尾 */
    memset(&m, 0, sizeof(m));
    m.p = "7";
    m.len = 1U;
    m.eof = true;
    ctx_reset(&ctx);
    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx,
                              strbuf, sizeof(strbuf)), JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_INT((int)ctx.last_num, 7);
    tf_end();
}

void ut_json_in(void)
{
    test_in_basic();
    test_in_incremental();
    test_in_unicode();
    test_in_errors();
    test_in_reset_and_eof();
}
