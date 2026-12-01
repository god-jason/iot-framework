/*
 * struct_json_test.c - struct_json 直接互转单元测试
 *
 * 覆盖：标量、字符串、嵌套结构体、标量数组、字符串数组、结构体数组、
 * 未知字段跳过、缺失字段保留、错误码、缓冲区/流输出、转义与 Unicode。
 */

#include "test.h"
#include "struct.h"

#include <string.h>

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
};
static const st_desc_t s_cfg_desc = ST_DESC(st_cfg_t, s_cfg_fields);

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
        "\"items\":[{\"name\":\"i1\",\"id\":1},{\"name\":\"i2\",\"id\":2}]"
        "}";
    st_cfg_t c;
    char out[512];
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

    n = struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out));
    TF_CHECK_INT(n, (int)strlen(expect));
    TF_CHECK_STR(out, expect);
    tf_end();
}

static void test_defaults(void)
{
    st_cfg_t c;

    tf_begin("struct/json 缺失字段保留原值");
    memset(&c, 0x5A, sizeof(c));
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"i32\":7}", 0U),
                 ST_OK);
    TF_CHECK_INT(c.i32, 7);
    TF_CHECK_INT(c.u8, 0x5A);
    TF_CHECK_INT(c.name[0], 'Z');       /* 0x5A */

    /* null 不修改字段 */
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

static void test_errors(void)
{
    st_cfg_t c;
    char small[8];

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
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c,
                                       "{\"freqs\":[1,2,3,4,5]}", 0U),
                 ST_ERR_RANGE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"pos\":[]}", 0U),
                 ST_ERR_TYPE);
    TF_CHECK_INT(struct_json_from_text(&s_cfg_desc, &c, "{\"ok\":1}", 0U),
                 ST_ERR_TYPE);

    memset(&c, 0, sizeof(c));
    TF_CHECK_INT(struct_json_to_buf(&s_cfg_desc, &c, small, sizeof(small)),
                 ST_ERR_RANGE);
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
    tf_end();
}

/* 简单内存输出流 */
typedef struct {
    char     buf[512];
    uint32_t len;
} st_mem_out_t;

static int st_mem_write(stream_t *io, const void *buf, uint32_t len)
{
    st_mem_out_t *m = (st_mem_out_t *)io->user;

    if (m->len + len >= sizeof(m->buf)) {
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
    char out[256];
    int n;

    tf_begin("struct/json 流输出");
    memset(&c, 0, sizeof(c));
    c.ok = true;
    c.i32 = 42;
    c.pos.x = 1;
    c.pos.y = 2;

    memset(&m, 0, sizeof(m));
    memset(&io, 0, sizeof(io));
    io.write = st_mem_write;
    io.user = &m;
    TF_CHECK_INT(struct_json_to_stream(&s_cfg_desc, &c, &io), ST_OK);

    n = struct_json_to_buf(&s_cfg_desc, &c, out, sizeof(out));
    TF_CHECK_INT((int)m.len, n);
    TF_CHECK_STR(m.buf, out);
    tf_end();
}

void ut_struct(void)
{
    test_roundtrip();
    test_defaults();
    test_errors();
    test_unicode();
    test_stream();
}
