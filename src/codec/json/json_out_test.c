/*
 * json_out_test.c - json_out 流式 JSON 序列化单元测试
 *
 * 覆盖：对象/数组/键/标量输出、暂存刷流与直写、误用错误码。
 */

#include "test.h"
#include "json_out.h"

#include <math.h>
#include <string.h>

/* ============================== 测试用流 ============================== */

typedef struct {
    char     buf[512];
    uint32_t len;
} mem_out_t;

static int mem_write(stream_t *st, const void *p, uint32_t n)
{
    mem_out_t *m = (mem_out_t *)st->user;

    if (m->len + n >= sizeof(m->buf)) {
        return -1;
    }
    memcpy(&m->buf[m->len], p, n);
    m->len += n;
    m->buf[m->len] = '\0';
    return (int)n;
}

/* ============================== 用例 ============================== */

/*
 * 构造一份包含对象/数组/字符串转义/布尔/null/整型/浮点/嵌套的文档，
 * 供输出用例复用；不检查返回值，错误由调用方通过 deinit 统一暴露。
 */
static void build_doc(json_out_t *o)
{
    json_out_object_begin(o);
    json_out_put_key(o, "id");
    json_out_put_int(o, 7);
    json_out_put_key(o, "ok");
    json_out_put_boolean(o, true);
    json_out_put_key(o, "temp");
    json_out_put_number(o, 36.5);
    json_out_put_key(o, "name");
    json_out_put_string(o, "dev \"A\"");
    json_out_put_key(o, "nil");
    json_out_put_null(o);
    json_out_put_key(o, "list");
    json_out_array_begin(o);
    json_out_push_int(o, 1);
    json_out_push_int(o, 2);
    json_out_array_end(o);
    json_out_put_key(o, "nest");
    json_out_object_begin(o);
    json_out_put_key(o, "x");
    json_out_put_int(o, 3);
    json_out_object_end(o);
    json_out_object_end(o);
}

/*
 * 完整文档输出：验证紧凑格式、逗号/冒号自动插入、字符串内引号转义、
 * 浮点定点表示以及数组嵌套结构逐字节一致。
 */
static void test_out(void)
{
    static const char expect[] =
        "{\"id\":7,\"ok\":true,\"temp\":36.5,\"name\":\"dev \\\"A\\\"\","
        "\"nil\":null,\"list\":[1,2],\"nest\":{\"x\":3}}";
    mem_out_t m;
    stream_t io;
    json_out_t o;

    tf_begin("json_out/输出");
    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = mem_write;
    io.user = &m;

    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    build_doc(&o);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, expect);
    tf_end();
}

/*
 * 误用路径：重复根值、键写在非对象/数组内、对象漏键直接写值、
 * 类型不匹配的闭合、空文档。
 * 断言意图：非法调用序列必须返回 ERR_PARAM，而不是静默输出坏 JSON；
 * 空文档 deinit 应视为合法。
 */
static void test_out_errors(void)
{
    mem_out_t m;
    stream_t io;
    json_out_t o;

    tf_begin("json_out/误用");
    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = mem_write;
    io.user = &m;

    TF_CHECK_INT(json_out_init(NULL, &io), JSON_OUT_ERR_PARAM);

    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_int(&o, 1), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_int(&o, 2), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);

    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_key(&o, "x"), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_array_begin(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_key(&o, "x"), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_push_int(&o, 1), JSON_OUT_OK);
    TF_CHECK_INT(json_out_object_end(&o), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_array_end(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);

    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_object_begin(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_int(&o, 1), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_put_key(&o, "a"), JSON_OUT_OK);
    TF_CHECK_INT(json_out_object_end(&o), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_put_null(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_object_end(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);

    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_array_end(&o), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    tf_end();
}

/*
 * 字符串长度接口：put_string_len 按显式长度截取；put_string_n 以定长数组
 * 为输入，只在 cap-1 内查找 '\0'，不得越界读出数组尾部。
 * 断言意图：两种接口的边界语义不同，输出都应为完整合法字符串。
 */
static void test_out_string_apis(void)
{
    mem_out_t m;
    stream_t io;
    json_out_t o;
    char arr[4] = { 'a', 'b', 'c', 'd' };

    tf_begin("json_out/字符串长度接口");

    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = mem_write;
    io.user = &m;
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_string_len(&o, "abcdef", 3U), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "\"abc\"");

    memset(&m, 0, sizeof(m));
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_string_n(&o, arr, sizeof(arr)), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "\"abc\"");

    memset(&m, 0, sizeof(m));
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_string_len(&o, "abcdef", 6U), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "\"abcdef\"");
    tf_end();
}

/*
 * 浮点边界：NaN、Inf、超出定点范围（1e20）统一输出 null；
 * 1e18 仍在可表示范围内，必须输出非 null。
 * 断言意图：保证输出始终是合法 JSON 数字或 null，不产生 "nan"/"inf"。
 */
static void test_out_float_edges(void)
{
    mem_out_t m;
    stream_t io;
    json_out_t o;

    tf_begin("json_out/浮点边界");

    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = mem_write;
    io.user = &m;
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_number(&o, NAN), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "null");

    memset(&m, 0, sizeof(m));
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_number(&o, (double)INFINITY), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "null");

    memset(&m, 0, sizeof(m));
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_number(&o, 1e20), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK_STR(m.buf, "null");

    memset(&m, 0, sizeof(m));
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_put_number(&o, 1e18), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);
    TF_CHECK(strcmp(m.buf, "null") != 0);
    tf_end();
}

/*
 * 结构校验：容器未闭合时 deinit 报错；未写任何值时合法；
 * 达到 JSON_OUT_MAX_DEPTH 后再开一层必须失败。
 * 断言意图：锁定深度上限与完整性检查边界。
 */
static void test_out_structure(void)
{
    mem_out_t m;
    stream_t io;
    json_out_t o;
    int i;

    tf_begin("json_out/结构校验");

    /* 容器未闭合 */
    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = mem_write;
    io.user = &m;
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_object_begin(&o), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_ERR_PARAM);

    /* 未写入任何值 */
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_OK);

    /* 嵌套深度上限 */
    TF_CHECK_INT(json_out_init(&o, &io), JSON_OUT_OK);
    for (i = 0; i < (int)JSON_OUT_MAX_DEPTH; i++) {
        TF_CHECK_INT(json_out_array_begin(&o), JSON_OUT_OK);
    }
    TF_CHECK_INT(json_out_array_begin(&o), JSON_OUT_ERR_PARAM);
    TF_CHECK_INT(json_out_deinit(&o), JSON_OUT_ERR_PARAM);
    tf_end();
}

/* json_out 测试入口：按顺序运行各用例。 */
void ut_json_out(void)
{
    test_out();
    test_out_errors();
    test_out_string_apis();
    test_out_float_edges();
    test_out_structure();
}
