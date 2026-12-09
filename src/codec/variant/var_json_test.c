/*
 * var_json_test.c - var_t 与 JSON 互转测试
 *
 * 覆盖标量序列化、数组/对象序列化、文本反序列化、转义、
 * 序列化-解析往返与解析边界。
 */

#include "test.h"
#include "var_json.h"

#include <string.h>

/* 序列化后再解析回来，用于往返一致性检查 */
/*
 * 往返辅助：先序列化再按标量语义解析回 out。
 * 序列化失败直接返回 false；text 由本函数释放，out 与 buf 归调用方所有。
 */
static bool roundtrip(const var_t *in, var_t *out, char *buf, uint32_t cap)
{
    char *text = var_to_json(in);
    bool ok;

    if (text == NULL) {
        return false;
    }
    ok = var_from_json(text, out, buf, cap);
    var_free_json(text);
    return ok;
}

/* var_json 测试入口：分组覆盖标量/容器序列化、文本反序列化、转义、往返与边界。 */
void ut_var_json(void)
{
    var_t v;
    var_t out;
    var_t elem[2];
    vec_t arr;
    map_t obj;
    char buf[16];
    char *s;

    /* 标量序列化：NONE→null、BOOL→true、负 int32、float32 定点、字符串加引号；
     * 同时验证 NULL 入参返回 NULL。 */
    tf_begin("var_json/标量序列化");
    var_init(&v);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "null");
    var_free_json(s);

    var_set_bool(&v, true);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "true");
    var_free_json(s);

    var_set_int32(&v, -42);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "-42");
    var_free_json(s);

    var_set_float32(&v, 1.5f);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "1.5");
    var_free_json(s);

    var_set_string(&v, "abc");
    s = var_to_json(&v);
    TF_CHECK_STR(s, "\"abc\"");
    var_free_json(s);

    TF_CHECK(var_to_json(NULL) == NULL);
    tf_end();

    /* 手工构造借用型 vec/map：验证数组按 var_t 布局读取元素，
     * 且空对象无需 map_init 就能输出 "{}"。 */
    tf_begin("var_json/数组与对象");
    var_set_int32(&elem[0], 1);
    var_set_string(&elem[1], "x");
    memset(&arr, 0, sizeof(arr));
    arr.data = (uint8_t *)elem;
    arr.elem_size = (uint32_t)sizeof(var_t);
    arr.len = 2U;
    arr.cap = 2U;
    var_set_array(&v, &arr);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "[1,\"x\"]");
    var_free_json(s);

    memset(&obj, 0, sizeof(obj));       /* 空对象无需 map_init */
    var_set_object(&v, &obj);
    s = var_to_json(&v);
    TF_CHECK_STR(s, "{}");
    var_free_json(s);
    tf_end();

    /* 标量反序列化：类型标记与值正确；字符串必须落入调用方 buf（指针相等）；
     * 无 buf 时拒绝字符串；标量模式拒绝数组/对象；非法文本失败。 */
    tf_begin("var_json/文本反序列化");
    TF_CHECK(var_from_json("null", &v, NULL, 0U));
    TF_CHECK(v.type == VAR_NONE);
    TF_CHECK(var_from_json("true", &v, NULL, 0U));
    TF_CHECK(v.type == VAR_BOOL);
    TF_CHECK(v.value.b);
    TF_CHECK(var_from_json("-7", &v, NULL, 0U));
    TF_CHECK(v.type == VAR_INT32);
    TF_CHECK_INT(v.value.i32, -7);
    TF_CHECK(var_from_json("2.5", &v, NULL, 0U));
    TF_CHECK(v.type == VAR_FLOAT32);

    buf[0] = '\0';
    TF_CHECK(var_from_json("\"hello\"", &v, buf, sizeof(buf)));
    TF_CHECK(v.type == VAR_STRING);
    TF_CHECK_STR(var_get_string(&v), "hello");
    TF_CHECK(var_get_string(&v) == buf);

    TF_CHECK(!var_from_json("\"x\"", &v, NULL, 0U));   /* 无缓冲不接受字符串 */
    TF_CHECK(!var_from_json("[1,2]", &v, NULL, 0U));   /* 数组不支持 */
    TF_CHECK(!var_from_json("{}", &v, NULL, 0U));      /* 对象不支持 */
    TF_CHECK(!var_from_json("bad json", &v, NULL, 0U));
    tf_end();

    /* 转义：写出时引号与换行转义为 \" 与 \n；读入 \u4E2D 解码为 3 字节 UTF-8，
     * 与前面的 'A' 合计 4 字节。 */
    tf_begin("var_json/转义");
    var_set_string(&v, "a\"b\n");
    s = var_to_json(&v);
    TF_CHECK_STR(s, "\"a\\\"b\\n\"");
    var_free_json(s);

    buf[0] = '\0';
    TF_CHECK(var_from_json("\"A\\u4E2D\"", &v, buf, sizeof(buf)));
    TF_CHECK_STR(var_get_string(&v), "A\xE4\xB8\xAD");  /* 中 = U+4E2D */
    TF_CHECK_INT((int)strlen(var_get_string(&v)), 4);
    tf_end();

    /* 往返一致性：int32 两端边界、float32、bool、NONE 与含转义字符串，
     * 序列化后再解析，类型与值都必须保持不变。 */
    tf_begin("var_json/往返");
    var_set_int32(&v, INT32_MIN);
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_INT32);
    TF_CHECK(out.value.i32 == INT32_MIN);

    var_set_int32(&v, INT32_MAX);
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_INT32);
    TF_CHECK(out.value.i32 == INT32_MAX);

    var_set_float32(&v, 3.25f);
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_FLOAT32);
    TF_CHECK(out.value.f32 == 3.25f);

    var_set_bool(&v, false);
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_BOOL);
    TF_CHECK(out.value.b == false);

    var_init(&v);
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_NONE);

    var_set_string(&v, "a\"b\\c\n");
    TF_CHECK(roundtrip(&v, &out, buf, sizeof(buf)));
    TF_CHECK(out.type == VAR_STRING);
    TF_CHECK_STR(out.value.s, "a\"b\\c\n");
    tf_end();

    /* 解析边界：多值/残缺数字/缺指数/未闭合字符串/空输入均失败；
     * 超出 int32 的正整数降级为 float32，INT32_MIN 仍为 int32；空字符串清空 buf。 */
    tf_begin("var_json/解析边界");
    TF_CHECK(!var_from_json("1 2", &v, NULL, 0U));        /* 多个值 */
    TF_CHECK(!var_from_json("-", &v, NULL, 0U));          /* 缺数字 */
    TF_CHECK(!var_from_json("1e", &v, NULL, 0U));         /* 缺指数 */
    TF_CHECK(!var_from_json("\"abc", &v, buf, sizeof(buf)));  /* 未闭合 */
    TF_CHECK(!var_from_json("", &v, NULL, 0U));           /* 空输入 */

    TF_CHECK(var_from_json("3000000000", &v, NULL, 0U));  /* 超 int32 -> 浮点 */
    TF_CHECK(v.type == VAR_FLOAT32);
    TF_CHECK(var_from_json("-2147483648", &v, NULL, 0U));
    TF_CHECK(v.type == VAR_INT32);
    TF_CHECK(v.value.i32 == INT32_MIN);

    buf[0] = 'x';
    TF_CHECK(var_from_json("\"\"", &v, buf, sizeof(buf))); /* 空字符串 */
    TF_CHECK(var_get_string(&v) == buf);
    TF_CHECK_INT(buf[0], 0);
    tf_end();

    /* 长键与深度：键超过 VJ_KEY_MAX 必须失败而不能截断后复用槽位；
     * 4 层嵌套可解析，VAR_JSON_MAX_DEPTH+1 层必须因超限失败。 */
    tf_begin("var_json/长键与嵌套深度");
    {
        char json[300];
        char key[160];
        char parsebuf[512];
        size_t n = 0U;
        uint32_t i;

        /* 超长键必须解析失败，不能静默截断造成键冲突 */
        memset(key, 'k', sizeof(key) - 1U);
        key[sizeof(key) - 1U] = '\0';
        json[n++] = '{';
        json[n++] = '"';
        memcpy(&json[n], key, sizeof(key) - 1U);
        n += sizeof(key) - 1U;
        memcpy(&json[n], "\":1}", 4U);
        n += 4U;
        TF_CHECK(!var_from_json_ex(json, &v, parsebuf, sizeof(parsebuf)));
    }

    /* VAR_JSON_MAX_DEPTH 层可解析，再多一层必须失败 */
    {
        char deep[96];
        uint32_t depth = VAR_JSON_MAX_DEPTH;
        uint32_t j;

        TF_CHECK(depth + 2U < sizeof(deep));
        /* 正常深度（4 层数组）可解析 */
        for (j = 0U; j < 4U; j++) {
            deep[j] = '[';
            deep[5U + j] = ']';
        }
        deep[4] = '1';
        deep[9] = '\0';
        TF_CHECK(var_from_json_ex(deep, &v, NULL, 0U));
        var_free(&v);

        /* 超过配置上限一层必须失败 */
        for (j = 0U; j < depth + 1U; j++) {
            deep[j] = '[';
            deep[depth + 2U + j] = ']';
        }
        deep[depth + 1U] = '1';
        deep[(depth + 1U) * 2U + 1U] = '\0';
        TF_CHECK(!var_from_json_ex(deep, &v, NULL, 0U));
    }
    tf_end();
}
