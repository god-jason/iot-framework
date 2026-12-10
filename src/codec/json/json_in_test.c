/*
 * json_in_test.c - json_in 流式 JSON 反序列化单元测试
 *
 * 覆盖：输入回调（对象/数组/成员/元素/标量）、增量读取、Unicode、
 *       错误语法、reset 复用、EOF 收尾与缓冲上限。
 */

#include "test.h"
#include "json_in.h"
#include "json_num.h"
#include "libc/libc.h"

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

static bool on_object(void *ctx)
{
    log_add((in_ctx_t *)ctx, '{');
    return true;
}

static bool on_object_end(void *ctx)
{
    log_add((in_ctx_t *)ctx, '}');
    return true;
}

static bool on_array(void *ctx)
{
    log_add((in_ctx_t *)ctx, '[');
    return true;
}

static bool on_array_end(void *ctx)
{
    log_add((in_ctx_t *)ctx, ']');
    return true;
}

static bool on_member(void *ctx, const char *key)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'k');
    log_key(c, key);
    return true;
}

static bool on_item(void *ctx, uint32_t index)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'i');
    c->items++;
    (void)index;
    return true;
}

static bool on_string(void *ctx, const char *str)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 's');
    libc_copy(c->last_str, sizeof(c->last_str), str);
    return true;
}

static bool on_number(void *ctx, const char *raw, double value)
{
    in_ctx_t *c = (in_ctx_t *)ctx;

    log_add(c, 'n');
    libc_copy(c->last_raw, sizeof(c->last_raw), raw);
    c->last_num = value;
    return true;
}

static bool on_boolean(void *ctx, bool value)
{
    log_add((in_ctx_t *)ctx, value ? 't' : 'f');
    return true;
}

static bool on_null(void *ctx)
{
    log_add((in_ctx_t *)ctx, 'z');
    return true;
}

static const json_in_cb_t s_cb = {
    on_object, on_object_end, on_array, on_array_end,
    on_member, on_item, on_string, on_number, on_boolean, on_null
};

static void ctx_reset(in_ctx_t *c)
{
    memset(c, 0, sizeof(*c));
}

/* ============================== 用例 ============================== */

/*
 * 基础文档：对象 + 数组 + 嵌套对象，覆盖全部回调序列。
 * 断言意图：回调调用顺序（log 串）、键收集顺序、最后字符串/数字的原样
 * 文本与数值、数组元素计数；用于锁定状态机与回调协议不被回归破坏。
 */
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

/*
 * 增量读取：流先只暴露半个文档，read 应返回 MORE/NONE 而非错误。
 * 断言意图：分片边界不会破坏解析状态；补全后一次 read 能收敛到 DONE，
 * 且数字在真正遇到分隔符时才收尾。
 */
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

/*
 * 转义与 Unicode：\u4e2d\u6587 应解码为 UTF-8 字节序列，\n 应为换行。
 * 断言意图：验证 \uXXXX 解码与简单转义的组合正确性（含多字节编码）。
 */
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

/*
 * 错误路径：缺值（{"a":}）、尾逗号（[1,]）、键超长、嵌套超深、
 * 以及 NULL 解析器参数。
 * 断言意图：这些都必须返回 JSON_IN_ERROR / JSON_IN_ERR_PARAM，
 * 尤其键截断绝不能因选项而放行。
 */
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

/*
 * reset 复用与 EOF 收尾：同一流上先解析 "{}"，reset 后继续解析后续对象；
 * 顶层裸数字在流关闭（EOF）时应自动收尾。
 * 断言意图：reset 不清空流剩余字节；数字收尾不会误报截断错误。
 */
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

/* 解析一段完整文本；流在文本末尾返回 EOF */
static int in_parse_text(const char *doc, const json_in_cb_t *cb,
                         in_ctx_t *ctx, char *buf, uint32_t cap)
{
    str_in_t m;
    stream_t io;
    json_in_t in;

    memset(&m, 0, sizeof(m));
    m.p = doc;
    m.len = (uint32_t)strlen(doc);
    m.eof = true;
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    return (json_in_init(&in, &io, cb, ctx, buf, cap) == JSON_IN_OK)
               ? json_in_read(&in, STREAM_NO_WAIT)
               : JSON_IN_ERROR;
}

/*
 * 顶层标量：字符串、整数、true、null、带指数小数。
 * 断言意图：根位置不是容器时也应被接受，且各自回调正确触发。
 */
static void test_in_scalars(void)
{
    in_ctx_t ctx;
    char buf[32];

    tf_begin("json_in/顶层标量");
    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("\"hi\"", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "s");
    TF_CHECK_STR(ctx.last_str, "hi");

    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("42", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "n");
    TF_CHECK_INT((int)ctx.last_num, 42);

    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("true", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "t");

    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("null", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_STR(ctx.log, "z");

    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("-0.25e2", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_NEAR(ctx.last_num, -25.0, 1e-9);
    tf_end();
}

/*
 * 数字文法：拒绝前导零、裸小数点、空指数、单独负号、显式正号等；
 * 接受 0、-0、1E+5、10.5e-3。
 * 断言意图：防止宽松解析放过非法数字文本。
 */
static void test_in_number_strict(void)
{
    static const char *bad[] = {
        "{\"a\":01}", "{\"a\":1.}", "{\"a\":1.e5}",
        "{\"a\":-}", "{\"a\":+1}", "{\"a\":1e}"
    };
    char buf[32];
    in_ctx_t ctx;
    uint32_t i;

    tf_begin("json_in/数字文法");
    ctx_reset(&ctx);
    for (i = 0U; i < sizeof(bad) / sizeof(bad[0]); i++) {
        TF_CHECK_INT(in_parse_text(bad[i], &s_cb, &ctx, buf, sizeof(buf)),
                     JSON_IN_ERROR);
    }
    TF_CHECK_INT(in_parse_text("{\"a\":0}", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_INT(in_parse_text("{\"a\":-0}", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_INT(in_parse_text("{\"a\":1E+5}", &s_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_DONE);
    TF_CHECK_INT(in_parse_text("{\"a\":10.5e-3}", &s_cb, &ctx, buf,
                               sizeof(buf)), JSON_IN_DONE);
    tf_end();
}

/*
 * \u0000 必须被拒绝（会截断 C 字符串），普通转义 \t 应正常解码。
 * 断言意图：确认控制字符语义边界与转义表处理。
 */
static void test_in_control_escape(void)
{
    in_ctx_t ctx;
    char buf[32];

    tf_begin("json_in/\\u0000 与转义");
    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("{\"u\":\"\\u0000\"}", &s_cb, &ctx,
                               buf, sizeof(buf)), JSON_IN_ERROR);
    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("{\"u\":\"a\\tb\"}", &s_cb, &ctx,
                               buf, sizeof(buf)), JSON_IN_DONE);
    TF_CHECK_STR(ctx.last_str, "a\tb");
    tf_end();
}

/*
 * 截断选项：JSON_IN_TRUNCATE_STR 下超长值被截到 strcap-1；键超长仍报错。
 * 断言意图：区分“值可截断、键不可截断”的所有权/安全策略。
 */
static void test_in_truncate(void)
{
    str_in_t m;
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[8];

    tf_begin("json_in/截断选项");
    memset(&m, 0, sizeof(m));
    m.p = "{\"s\":\"abcdefghij\"}";
    m.len = (uint32_t)strlen(m.p);
    memset(&io, 0, sizeof(io));
    io.read = str_read;
    io.user = &m;
    ctx_reset(&ctx);

    TF_CHECK_INT(json_in_init_ex(&in, &io, &s_cb, &ctx, strbuf,
                                 sizeof(strbuf), JSON_IN_TRUNCATE_STR),
                 JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_DONE);
    TF_CHECK_STR(ctx.last_str, "abcdefg");  /* strcap 8 -> 最多 7 字符 */

    /* 键超长始终报错，不受截断选项影响 */
    memset(&m, 0, sizeof(m));
    m.p = "{\"abcdefghij\":1}";
    m.len = (uint32_t)strlen(m.p);
    ctx_reset(&ctx);
    TF_CHECK_INT(json_in_init_ex(&in, &io, &s_cb, &ctx, strbuf,
                                 sizeof(strbuf), JSON_IN_TRUNCATE_STR),
                 JSON_IN_OK);
    TF_CHECK_INT(json_in_read(&in, STREAM_NO_WAIT), JSON_IN_ERROR);
    tf_end();
}

/*
 * 内存喂入：分两段 feed，第二段含文档结束后的多余字节。
 * 断言意图：consumed 精确停在根值结束处，多余数据不被吞掉，便于上层接力。
 */
static void test_in_feed(void)
{
    stream_t io;
    json_in_t in;
    in_ctx_t ctx;
    char strbuf[32];
    uint32_t used = 0U;

    tf_begin("json_in/内存喂入");
    memset(&io, 0, sizeof(io));     /* feed 不使用 io，仅要求非 NULL */
    ctx_reset(&ctx);
    TF_CHECK_INT(json_in_init(&in, &io, &s_cb, &ctx, strbuf, sizeof(strbuf)),
                 JSON_IN_OK);
    TF_CHECK_INT(json_in_feed(&in, "{\"a\":1", 6U, &used), JSON_IN_MORE);
    TF_CHECK_INT((int)used, 6);
    TF_CHECK_INT(json_in_feed(&in, ",\"b\":2}rest", 11U, &used), JSON_IN_DONE);
    TF_CHECK_INT((int)used, 7);
    TF_CHECK_STR(ctx.log, "{knkn}");
    TF_CHECK_INT((int)ctx.last_num, 2);
    tf_end();
}

/* 回调返回 false 时解析必须立即中止并报错（这里是 on_object 拒绝）。 */
static bool abort_on_object(void *ctx)
{
    (void)ctx;
    return false;
}

/*
 * 回调中止：on_object 返回 false，解析应立即失败而非继续消费输入。
 */
static void test_in_abort(void)
{
    static const json_in_cb_t abort_cb = {
        abort_on_object, NULL, NULL, NULL, NULL,
        NULL, NULL, NULL, NULL, NULL
    };
    in_ctx_t ctx;
    char buf[32];

    tf_begin("json_in/回调中止");
    ctx_reset(&ctx);
    TF_CHECK_INT(in_parse_text("{\"a\":1}", &abort_cb, &ctx, buf, sizeof(buf)),
                 JSON_IN_ERROR);
    tf_end();
}

/* 物模型整数文本：允许空白、H/I/C/D 前缀和 0x 十六进制。 */
static void test_parse_int64(void)
{
    bool neg = false;
    uint64_t mag = 0U;

    tf_begin("json/parse_int64");
    TF_CHECK(json_parse_int64("123", &neg, &mag) && !neg && mag == 123U);
    TF_CHECK(json_parse_int64(" -12 ", &neg, &mag) && neg && mag == 12U);
    TF_CHECK(json_parse_int64("0x7B", &neg, &mag) && !neg && mag == 123U);
    TF_CHECK(json_parse_int64("H0012", &neg, &mag) && !neg && mag == 12U);
    TF_CHECK(json_parse_int64("I3", &neg, &mag) && !neg && mag == 3U);
    TF_CHECK(json_parse_int64("+7", &neg, &mag) && !neg && mag == 7U);
    TF_CHECK(!json_parse_int64("-0x10", &neg, &mag));
    TF_CHECK(!json_parse_int64("0x", &neg, &mag));
    TF_CHECK(!json_parse_int64("12abc", &neg, &mag));
    TF_CHECK(!json_parse_int64("H", &neg, &mag));
    TF_CHECK(!json_parse_int64("", &neg, &mag));
    TF_CHECK(!json_parse_int64(NULL, &neg, &mag));
    tf_end();
}

/* json_in 测试入口：按顺序运行各用例。 */
void ut_json_in(void)
{
    test_in_basic();
    test_in_incremental();
    test_in_unicode();
    test_in_errors();
    test_in_reset_and_eof();
    test_in_scalars();
    test_in_number_strict();
    test_in_control_escape();
    test_in_truncate();
    test_in_feed();
    test_in_abort();
    test_parse_int64();
}
