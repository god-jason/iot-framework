/*
 * struct_json_test.c - struct_json 描述表 API 单元测试
 *
 * 覆盖：全部标量、字符串、嵌套结构体、定长数组、字符串数组、结构体数组、
 *       变长数组（vec）、变长结构体数组（vec_obj）、
 *       未知字段跳过、缺失字段保留、null 不修改、错误码、截断选项、
 *       转义与 Unicode、缓冲区/文本/流输出。
 *
 * 仅由 app-test 编译运行。
 */

#include "test.h"
#include "struct.h"

#include <string.h>

/* ============================== 测试结构体 ============================== */

typedef struct {
    int32_t x;
    int32_t y;
} st_point_t;

typedef struct {
    char    name[12];
    uint8_t id;
} st_item_t;

typedef struct {
    bool     ok;
    int8_t   i8;
    uint8_t  u8;
    int16_t  i16;
    uint16_t u16;
    int32_t  i32;
    uint32_t u32;
    int64_t  i64;
    uint64_t u64;
    float    f32;
    double   f64;
    char     name[16];
    st_point_t pos;
    uint16_t freqs[4];
    char     tags[3][8];
    st_item_t items[2];
    vec_t    samples;       /* 变长标量数组 */
    vec_t    children;      /* 变长结构体数组 */
} st_cfg_t;

static const st_field_t s_point_fields[] = {
    STF_I32(st_point_t, x),
    STF_I32(st_point_t, y),
};
static const st_desc_t s_point_desc = ST_DESC(st_point_t, s_point_fields);

static const st_field_t s_item_fields[] = {
    STF_STR(st_item_t, name),
    STF_U8(st_item_t, id),
};
static const st_desc_t s_item_desc = ST_DESC(st_item_t, s_item_fields);

static const st_field_t s_cfg_fields[] = {
    STF_BOOL(st_cfg_t, ok),
    STF_I8(st_cfg_t, i8),
    STF_U8(st_cfg_t, u8),
    STF_I16(st_cfg_t, i16),
    STF_U16(st_cfg_t, u16),
    STF_I32(st_cfg_t, i32),
    STF_U32(st_cfg_t, u32),
    STF_I64(st_cfg_t, i64),
    STF_U64(st_cfg_t, u64),
    STF_F32(st_cfg_t, f32),
    STF_F64(st_cfg_t, f64),
    STF_STR(st_cfg_t, name),
    STF_OBJ(st_cfg_t, pos, &s_point_desc),
    STF_ARR(st_cfg_t, freqs, VAR_UINT16),
    STF_ARR(st_cfg_t, tags, VAR_STRING),
    STF_ARR_OBJ(st_cfg_t, items, &s_item_desc),
    STF_VEC(st_cfg_t, samples, VAR_INT32),
    STF_VEC_OBJ(st_cfg_t, children, &s_point_desc),
};
static const st_desc_t s_cfg_desc = ST_DESC(st_cfg_t, s_cfg_fields);

/* ============================== 枚举测试结构体 ============================== */

typedef enum {
    MODE_OFF = 0,
    MODE_AUTO = 1,
    MODE_MANUAL = 2
} mode_e;

static const st_enum_item_t s_mode_items[] = {
    { "off",    0 },
    { "auto",   1 },
    { "manual", 2 },
};
static const st_enum_t s_mode_enum = { s_mode_items, 3 };

static const st_enum_item_t s_level_items[] = {
    { "low",  1 },
    { "high", 5 },
    { "bad",  200 },        /* 用于 int8 越界测试 */
};
static const st_enum_t s_level_enum = { s_level_items, 3 };

#define ENUM_CFG_FIELDS(X) \
    X(enum,     mode,      &s_mode_enum) \
    X(enum8,    level,     &s_level_enum) \
    X(enum16,   code,      &s_mode_enum) \
    X(enum_e,   real_mode, mode_e, &s_mode_enum) \
    X(arr_enum, modes, 3,  &s_mode_enum) \
    X(vec_enum, vmodes,    &s_mode_enum)

STRUCT_DEFINE(st_enum_cfg_t, ENUM_CFG_FIELDS)

/* 释放 cfg 的动态字段（point 无动态字段，直接 deinit 即可） */
static void cfg_free(st_cfg_t *c)
{
    vec_deinit(&c->samples);
    vec_deinit(&c->children);
}

/* ============================== 用例 ============================== */

static void test_roundtrip(void)
{
    static const char json[] =
        "{"
        "\"ok\":true,"
        "\"i8\":-5,"
        "\"u8\":200,"
        "\"i16\":-1000,"
        "\"u16\":60000,"
        "\"i32\":-123456,"
        "\"u32\":4000000000,"
        "\"i64\":-9000000000,"
        "\"u64\":18000000000,"
        "\"f32\":3.5,"
        "\"f64\":-2.25,"
        "\"name\":\"dev \\\"A\\\"\","
        "\"pos\":{\"x\":10,\"y\":-20},"
        "\"freqs\":[1,2,3,4],"
        "\"tags\":[\"aa\",\"bb\",\"cc\"],"
        "\"items\":[{\"name\":\"i1\",\"id\":1},{\"name\":\"i2\",\"id\":2}],"
        "\"samples\":[7,8],"
        "\"children\":[{\"x\":1,\"y\":2}],"
        "\"unknown\":{\"a\":[1,2]}"
        "}";
    static const char expect[] =
        "{"
        "\"ok\":true,"
        "\"i8\":-5,"
        "\"u8\":200,"
        "\"i16\":-1000,"
        "\"u16\":60000,"
        "\"i32\":-123456,"
        "\"u32\":4000000000,"
        "\"i64\":-9000000000,"
        "\"u64\":18000000000,"
        "\"f32\":3.5,"
        "\"f64\":-2.25,"
        "\"name\":\"dev \\\"A\\\"\","
        "\"pos\":{\"x\":10,\"y\":-20},"
        "\"freqs\":[1,2,3,4],"
        "\"tags\":[\"aa\",\"bb\",\"cc\"],"
        "\"items\":[{\"name\":\"i1\",\"id\":1},{\"name\":\"i2\",\"id\":2}],"
        "\"samples\":[7,8],"
        "\"children\":[{\"x\":1,\"y\":2}]"
        "}";
    st_cfg_t c;
    char out[1024];
    char *text;
    int n;

    tf_begin("struct/json 往返");
    memset(&c, 0, sizeof(c));
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, json, 0U), ST_OK);

    TF_CHECK(c.ok == true);
    TF_CHECK_INT(c.i8, -5);
    TF_CHECK_INT(c.u8, 200);
    TF_CHECK_INT(c.i16, -1000);
    TF_CHECK_INT(c.u16, 60000);
    TF_CHECK_INT(c.i32, -123456);
    TF_CHECK(c.u32 == 4000000000U);
    TF_CHECK(c.i64 == -9000000000LL);
    TF_CHECK(c.u64 == 18000000000ULL);
    TF_CHECK_NEAR(c.f32, 3.5f, 0.0001f);
    TF_CHECK_NEAR(c.f64, -2.25, 0.0001);
    TF_CHECK_STR(c.name, "dev \"A\"");
    TF_CHECK_INT(c.pos.x, 10);
    TF_CHECK_INT(c.pos.y, -20);
    TF_CHECK_INT(c.freqs[0], 1);
    TF_CHECK_INT(c.freqs[3], 4);
    TF_CHECK_STR(c.tags[0], "aa");
    TF_CHECK_STR(c.tags[2], "cc");
    TF_CHECK_STR(c.items[0].name, "i1");
    TF_CHECK_INT(c.items[1].id, 2);
    TF_CHECK_INT((int)vec_size(&c.samples), 2);
    TF_CHECK_INT(*(const int32_t *)vec_at(&c.samples, 1), 8);
    TF_CHECK_INT((int)vec_size(&c.children), 1);
    TF_CHECK_INT(((const st_point_t *)vec_at(&c.children, 0))->y, 2);

    n = struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out));
    TF_CHECK_INT(n, (int)strlen(expect));
    TF_CHECK_STR(out, expect);

    text = struct_json_to_text(&s_cfg_desc, &c);
    TF_CHECK(text != NULL);
    if (text != NULL) {
        TF_CHECK_STR(text, expect);
        var_free_json(text);
    }
    cfg_free(&c);
    tf_end();
}

static void test_defaults(void)
{
    st_cfg_t c;

    tf_begin("struct/json 缺失字段保留原值 / null 不修改");
    memset(&c, 0x5A, sizeof(c));
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"i32\":7}", 0U),
                 ST_OK);
    TF_CHECK_INT(c.i32, 7);
    TF_CHECK_INT(c.u8, 0x5A);
    TF_CHECK_INT(c.name[0], 'Z');       /* 0x5A */

    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"i32\":null}", 0U), ST_OK);
    TF_CHECK_INT(c.i32, 7);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"pos\":null,\"freqs\":null}", 0U),
                 ST_OK);
    TF_CHECK_INT(c.pos.x, (int32_t)0x5A5A5A5A);
    TF_CHECK_INT(c.freqs[0], 0x5A5A);
    tf_end();
}

static void test_arrays(void)
{
    st_cfg_t c;

    tf_begin("struct/json 定长数组部分写入");
    memset(&c, 0, sizeof(c));
    c.freqs[0] = 9;
    c.freqs[1] = 8;
    c.freqs[2] = 7;
    c.freqs[3] = 6;

    /* 元素少于容量：未出现的保持原值 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"freqs\":[1]}", 0U), ST_OK);
    TF_CHECK_INT(c.freqs[0], 1);
    TF_CHECK_INT(c.freqs[1], 8);
    TF_CHECK_INT(c.freqs[3], 6);

    /* null 元素：不修改该元素 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"freqs\":[null,2]}", 0U), ST_OK);
    TF_CHECK_INT(c.freqs[0], 1);
    TF_CHECK_INT(c.freqs[1], 2);

    /* 元素多于容量：RANGE */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"freqs\":[1,2,3,4,5]}", 0U),
                 ST_ERR_RANGE);
    cfg_free(&c);
    tf_end();
}

static void test_errors(void)
{
    st_cfg_t c;
    char small[8];
    const char *prefixed = "{\"i16\":7}trailing";
    char deep[160];
    int i;
    size_t k;
    size_t pos;

    tf_begin("struct/json 错误码");
    memset(&c, 0, sizeof(c));

    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"i32\":}", 0U),
                 ST_ERR_PARSE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"i32\":\"x\"}", 0U),
                 ST_ERR_TYPE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"u8\":300}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"name\":\"0123456789abcdefgh\"}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"pos\":[]}", 0U),
                 ST_ERR_TYPE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"ok\":1}", 0U),
                 ST_ERR_TYPE);

    /* 顶层必须是 object */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "[]", 0U),
                 ST_ERR_TYPE);
    /* 空输入：顶层不是 object */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "", 0U),
                 ST_ERR_TYPE);
    /* 末尾有多余内容 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{}x", 0U),
                 ST_ERR_PARSE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{}", 0U), ST_OK);

    /* 显式长度：只解析前缀 */
    k = strlen("{\"i16\":7}");
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, prefixed, (uint32_t)k),
                 ST_OK);
    TF_CHECK_INT(c.i16, 7);

    /* 未知字段深度超限 */
    pos = 0U;
    memcpy(deep + pos, "{\"junk\":", 8U);
    pos += 8U;
    for (i = 0; i < 20; i++) {
        deep[pos++] = '[';
    }
    for (i = 0; i < 20; i++) {
        deep[pos++] = ']';
    }
    deep[pos++] = '}';
    deep[pos] = '\0';
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, deep, 0U),
                 ST_ERR_DEPTH);

    /* 参数非法 */
    TF_CHECK_INT(struct_json_from_text(NULL, &c, "{}", 0U), ST_ERR_PARAM);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, NULL, "{}", 0U),
                 ST_ERR_PARAM);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, NULL, 0U),
                 ST_ERR_PARAM);
    TF_CHECK_INT(struct_json_to_buf(&s_cfg_desc, &c, NULL, sizeof(small)),
                 ST_ERR_PARAM);
    TF_CHECK_INT(struct_json_to_buf(&s_cfg_desc, &c, small, 0U),
                 ST_ERR_PARAM);
    TF_CHECK_INT(struct_json_to_buf(NULL, &c, small, sizeof(small)),
                 ST_ERR_PARAM);

    /* 输出缓冲不足 */
    TF_CHECK_INT(struct_json_to_buf(&s_cfg_desc, &c, small, sizeof(small)),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_to_stream(&s_cfg_desc, &c, NULL), ST_ERR_PARAM);
    cfg_free(&c);
    tf_end();
}

static void test_truncate(void)
{
    st_cfg_t c;

    tf_begin("struct/json 字符串截断选项");
    memset(&c, 0, sizeof(c));

    /* 默认超长报错（16 字符 > char name[16] 可容纳的 15 字符） */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"name\":\"0123456789abcdef\"}", 0U),
                 ST_ERR_RANGE);
    /* 启用截断：char name[16] -> 最多 15 字符 */
    TF_CHECK_INT(struct_json_from_text_ex(&s_cfg_desc, &c,
                                          "{\"name\":\"0123456789abcdef\"}",
                                          0U, ST_F_TRUNCATE_STR), ST_OK);
    TF_CHECK_STR(c.name, "0123456789abcde");

    /* 字符串数组元素同样按容量截断：char tags[3][8] -> 最多 7 字符 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"tags\":[\"123456789\"]}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text_ex(&s_cfg_desc, &c,
                                          "{\"tags\":[\"123456789\"]}",
                                          0U, ST_F_TRUNCATE_STR), ST_OK);
    TF_CHECK_STR(c.tags[0], "1234567");
    TF_CHECK_STR(c.tags[1], "");
    cfg_free(&c);
    tf_end();
}

static void test_unicode(void)
{
    st_cfg_t c;

    tf_begin("struct/json 转义与 Unicode");
    memset(&c, 0, sizeof(c));
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"name\":\"\\u4e2d\\u6587\\n\"}", 0U),
                 ST_OK);
    TF_CHECK_STR(c.name, "\xE4\xB8\xAD\xE6\x96\x87\n");
    cfg_free(&c);
    tf_end();
}

static void test_write(void)
{
    st_cfg_t c;
    char out[512];

    tf_begin("struct/json 数值输出");
    memset(&c, 0, sizeof(c));

    /* 非有限 / 超大浮点输出 null */
    c.f64 = 1e20;
    TF_CHECK(struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out)) > 0);
    TF_CHECK(strstr(out, "\"f64\":null") != NULL);

    /* 零值浮点输出 0 */
    c.f64 = 0.0;
    TF_CHECK(struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out)) > 0);
    TF_CHECK(strstr(out, "\"f64\":0") != NULL);

    /* 空 vec 输出 [] */
    TF_CHECK(strstr(out, "\"samples\":[]") != NULL);
    TF_CHECK(strstr(out, "\"children\":[]") != NULL);
    cfg_free(&c);
    tf_end();
}

/* 简单内存输出流 */
typedef struct {
    char     buf[1024];
    uint32_t len;
    uint32_t cap;
} st_mem_out_t;

static int st_mem_write(stream_t *io, const void *buf, uint32_t len)
{
    st_mem_out_t *m = (st_mem_out_t *)io->user;

    if (m->len + len >= m->cap) {
        return -1;
    }
    memcpy(&m->buf[m->len], buf, len);
    m->len += len;
    m->buf[m->len] = '\0';
    return (int)len;
}

static void test_stream(void)
{
    st_cfg_t c;
    st_mem_out_t m;
    stream_t io;
    char out[512];
    int n;

    tf_begin("struct/json 流输出");
    memset(&c, 0, sizeof(c));
    c.ok = true;
    c.i32 = 42;
    c.pos.x = 1;
    c.pos.y = 2;

    memset(&m, 0, sizeof(m));
    m.cap = sizeof(m.buf);
    memset(&io, 0, sizeof(io));
    io.write = st_mem_write;
    io.user = &m;
    TF_CHECK_INT(struct_json_to_stream(&s_cfg_desc, &c, &io), ST_OK);

    n = struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out));
    TF_CHECK_INT((int)m.len, n);
    TF_CHECK_STR(m.buf, out);

    /* 写失败 -> ST_ERR_IO */
    memset(&m, 0, sizeof(m));
    m.cap = 4U;
    memset(&io, 0, sizeof(io));
    io.write = st_mem_write;
    io.user = &m;
    TF_CHECK_INT(struct_json_to_stream(&s_cfg_desc, &c, &io), ST_ERR_IO);

    /* STRUCT_DEFINE 生成的流接口：name##_to_json_stream / name##_from_json_stream */
    {
        st_enum_cfg_t ec;
        st_enum_cfg_t ei;
        string_stream_t ss;

        memset(&ec, 0, sizeof(ec));
        st_enum_cfg_t_defaults(&ec);
        ec.mode = 1;

        memset(&m, 0, sizeof(m));
        m.cap = sizeof(m.buf);
        memset(&io, 0, sizeof(io));
        io.write = st_mem_write;
        io.user = &m;
        TF_CHECK_INT(st_enum_cfg_t_to_json_stream(&ec, &io), ST_OK);

        TF_CHECK_INT(string_stream_open_read(&ss, m.buf, (uint32_t)m.len), 0);
        TF_CHECK(st_enum_cfg_t_from_json_stream(&ei, (stream_t *)&ss));
        TF_CHECK_INT(ei.mode, 1);

        st_enum_cfg_t_free(&ei);
        st_enum_cfg_t_free(&ec);
    }

    cfg_free(&c);
    tf_end();
}

static void test_enum(void)
{
    st_enum_cfg_t c;
    char out[256];

    tf_begin("struct/json 枚举名字映射");
    st_enum_cfg_t_defaults(&c);

    /* 名字解析：枚举标量、真实 C 枚举、定长数组、变长数组 */
    TF_CHECK_INT(struct_json_from_text(st_enum_cfg_t_desc(), &c,
        "{\"mode\":\"auto\",\"level\":\"high\",\"code\":\"manual\","
        "\"real_mode\":\"off\",\"modes\":[\"manual\",2],"
        "\"vmodes\":[\"auto\",\"off\"]}", 0U), ST_OK);
    TF_CHECK_INT(c.mode, MODE_AUTO);
    TF_CHECK_INT(c.level, 5);
    TF_CHECK_INT(c.code, 2);
    TF_CHECK_INT((int)c.real_mode, MODE_OFF);
    TF_CHECK_INT(c.modes[0], 2);
    TF_CHECK_INT(c.modes[1], 2);
    TF_CHECK_INT(c.modes[2], 0);
    TF_CHECK_INT((int)vec_size(&c.vmodes), 2);
    TF_CHECK_INT(*(const int32_t *)vec_at(&c.vmodes, 0), 1);
    TF_CHECK_INT(*(const int32_t *)vec_at(&c.vmodes, 1), 0);

    /* 数字输入仍可直接写入 */
    TF_CHECK_INT(struct_json_from_text(st_enum_cfg_t_desc(), &c,
                                       "{\"mode\":2}", 0U), ST_OK);
    TF_CHECK_INT(c.mode, MODE_MANUAL);

    /* 默认拒绝未知枚举名；显式 ST_F_ENUM_MAX 时取该宽度最大值 */
    TF_CHECK_INT(struct_json_from_text(st_enum_cfg_t_desc(), &c,
                                       "{\"mode\":\"unknown\"}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text_ex(st_enum_cfg_t_desc(), &c,
                                          "{\"mode\":\"unknown\"}", 0U,
                                          ST_F_ENUM_MAX), ST_OK);
    TF_CHECK_INT(c.mode, INT32_MAX);
    TF_CHECK_INT(struct_json_from_text_ex(st_enum_cfg_t_desc(), &c,
                                          "{\"level\":\"nope\"}", 0U,
                                          ST_F_ENUM_MAX), ST_OK);
    TF_CHECK_INT(c.level, INT8_MAX);
    TF_CHECK_INT(struct_json_from_text_ex(st_enum_cfg_t_desc(), &c,
                                          "{\"code\":\"nope\"}", 0U,
                                          ST_F_ENUM_MAX), ST_OK);
    TF_CHECK_INT(c.code, INT16_MAX);
    TF_CHECK_INT(struct_json_from_text(st_enum_cfg_t_desc(), &c,
                                       "{\"level\":\"bad\"}", 0U),
                 ST_ERR_RANGE);        /* 已知名字但超出 int8 */
    TF_CHECK_INT(struct_json_from_text(st_enum_cfg_t_desc(), &c,
                                       "{\"mode\":\"2\"}", 0U), ST_OK);
    TF_CHECK_INT(c.mode, MODE_MANUAL);

    /* 输出：已知值用名字，未定义值回退数字 */
    c.mode = MODE_AUTO;
    c.level = 5;
    c.code = 2;
    c.real_mode = MODE_MANUAL;
    c.modes[0] = 0;
    c.modes[1] = 2;
    c.modes[2] = 7;
    TF_CHECK(struct_json_to_buf(st_enum_cfg_t_desc(), &c, out, sizeof(out)) > 0);
    TF_CHECK(strstr(out, "\"mode\":\"auto\"") != NULL);
    TF_CHECK(strstr(out, "\"level\":\"high\"") != NULL);
    TF_CHECK(strstr(out, "\"code\":\"manual\"") != NULL);
    TF_CHECK(strstr(out, "\"real_mode\":\"manual\"") != NULL);
    TF_CHECK(strstr(out, "\"modes\":[\"off\",\"manual\",7]") != NULL);

    /* var 路径同样输出枚举名字 */
    {
        var_t vv;

        TF_CHECK(st_enum_cfg_t_to_var(&c, &vv));
        TF_CHECK_STR(var_object_get_str(&vv, "mode"), "auto");
        TF_CHECK_STR(var_object_get_str(&vv, "real_mode"), "manual");
        TF_CHECK_STR(var_array_get_str(var_object_get(&vv, "modes"), 0U),
                    "off");
        var_free(&vv);
    }

    /* ST_F_ROLLBACK：解析失败不改动目标对象 */
    c.mode = MODE_MANUAL;
    TF_CHECK_INT(struct_json_from_text_ex(st_enum_cfg_t_desc(), &c,
                                          "{\"mode\":", 0U,
                                          ST_F_ROLLBACK), ST_ERR_PARSE);
    TF_CHECK_INT(c.mode, MODE_MANUAL);

    st_enum_cfg_t_free(&c);
    tf_end();
}

static void test_int_string(void)
{
    st_cfg_t c;

    tf_begin("struct/json 整数字符串解析");
    memset(&c, 0, sizeof(c));

    /* 十进制 / 十六进制 / 寄存器前缀 / 前后空白 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
        "{\"i32\":\"0x7B\",\"u16\":\"H0012\",\"i8\":\"I3\","
        "\"u8\":\"0xFF\",\"i16\":\"-12\",\"u32\":\" 0x10 \","
        "\"i64\":\"-9223372036854775808\"}", 0U), ST_OK);
    TF_CHECK_INT(c.i32, 123);
    TF_CHECK_INT(c.u16, 12);
    TF_CHECK_INT(c.i8, 3);
    TF_CHECK_INT(c.u8, 255);
    TF_CHECK_INT(c.i16, -12);
    TF_CHECK(c.u32 == 16U);
    TF_CHECK(c.i64 == INT64_MIN);

    /* 越界 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"u8\":\"0x1FF\"}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"i8\":\"200\"}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"u32\":\"-1\"}", 0U),
                 ST_ERR_RANGE);

    /* 非法文本拒绝；浮点字段允许字符串数值 */
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"i32\":\"12abc\"}", 0U),
                 ST_ERR_TYPE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"i32\":\"0x\"}", 0U),
                 ST_ERR_TYPE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"f32\":\"1.5\"}", 0U),
                 ST_OK);                /* 浮点字段接受字符串数值 */
    TF_CHECK(c.f32 == 1.5f);

    cfg_free(&c);
    tf_end();
}

void ut_struct(void)
{
    test_roundtrip();
    test_defaults();
    test_arrays();
    test_errors();
    test_truncate();
    test_unicode();
    test_write();
    test_stream();
    test_enum();
    test_int_string();
}
