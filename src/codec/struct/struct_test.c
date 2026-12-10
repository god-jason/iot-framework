/*
 * struct_test.c - struct.h（STRUCT_DEFINE X 宏）单元测试
 *
 * 覆盖：字段声明与容量推导、默认值、struct<->var、struct<->JSON、
 *       复杂字段（obj / arr / arr_str / arr_obj）、
 *       变长字段（vec / vec_obj）、STRUCT_FREE。
 */

#include "test.h"
#include "struct.h"

/* ============================== 测试用类型 ============================== */

#define T_DEV_CFG(X) \
    X(int32,  id, 0) \
    X(bool,   enabled, true) \
    X(float32, temperature, 25.0f) \
    X(string, name, "device") \
    X(string, sn, "SN0001", 32)

STRUCT_DEFINE(t_dev, T_DEV_CFG)

#define T_ALL_CFG(X) \
    X(bool, b, false) \
    X(uint8, u8, 1) \
    X(int8, i8, -1) \
    X(uint16, u16, 2) \
    X(int16, i16, -2) \
    X(uint32, u32, 3) \
    X(int32, i32, -3) \
    X(uint64, u64, 4) \
    X(int64, i64, -4) \
    X(float32, f32, 1.5f) \
    X(float64, f64, 2.5) \
    X(string, s, "x", 8)

STRUCT_DEFINE(t_all, T_ALL_CFG)

#define T_GEO_CFG(X) \
    X(int32, x, 10) \
    X(int32, y, 20)

STRUCT_DEFINE(t_geo, T_GEO_CFG)

/* 定长复杂字段 */
#define T_CMP_CFG(X) \
    X(int32,   id, 1) \
    X(obj,     pos, t_geo) \
    X(arr,     freqs, uint16, 3) \
    X(arr_str, tags, 2, 8) \
    X(arr_obj, pts, t_geo, 2)

STRUCT_DEFINE(t_cmp, T_CMP_CFG)

/* 变长标量数组 */
#define T_VEC_CFG(X) \
    X(int32, id, 0) \
    X(vec,   samples, int32) \
    X(vec,   gains, float32) \
    X(vec_obj, points, t_geo)

STRUCT_DEFINE(t_vec, T_VEC_CFG)

/* vec_obj 元素内部再含 vec */
#define T_ITEM_CFG(X) \
    X(int32, id, 0) \
    X(vec,   values, int32)

STRUCT_DEFINE(t_item, T_ITEM_CFG)

#define T_BAG_CFG(X) \
    X(vec_obj, items, t_item)

STRUCT_DEFINE(t_bag, T_BAG_CFG)

/* ============================== 测试 ============================== */

/* struct.h 测试入口：各场景以 tf_begin/tf_end 分段顺序执行。 */
void ut_cfg(void)
{
    /* 容量推导：省略容量时用默认字面量长度；显式容量与数组维度按声明计算。 */
    tf_begin("struct/X 字段声明与容量");
    {
        TF_CHECK_INT((int)sizeof(((t_dev *)0)->name),
                     (int)sizeof("device"));        /* 省略容量取默认字面量 */
        TF_CHECK_INT((int)sizeof(((t_dev *)0)->sn), 32);
        TF_CHECK_INT((int)sizeof(((t_cmp *)0)->freqs),
                     3 * (int)sizeof(uint16_t));
        TF_CHECK_INT((int)sizeof(((t_cmp *)0)->tags), 2 * 8);
    }
    tf_end();

    /*
     * 默认值：STRUCT_DEFAULTS 应把标量/字符串/嵌套对象/定长数组都置为声明值，
     * vec 字段只初始化结构（size=0）并记录 elem_size。断言意图：默认值
     * 下发到每个字段，包括数组元素与嵌套子结构体。
     */
    tf_begin("struct/默认值");
    {
        t_dev d;
        t_cmp c;
        t_vec v;
        t_bag g;

        memset(&d, 0, sizeof(d));
        STRUCT_DEFAULTS(t_dev, &d);
        TF_CHECK_INT(d.id, 0);
        TF_CHECK(d.enabled == true);
        TF_CHECK_NEAR(d.temperature, 25.0f, 1e-6);
        TF_CHECK_STR(d.name, "device");
        TF_CHECK_STR(d.sn, "SN0001");

        memset(&c, 0, sizeof(c));
        STRUCT_DEFAULTS(t_cmp, &c);
        TF_CHECK_INT(c.id, 1);
        TF_CHECK_INT(c.pos.x, 10);
        TF_CHECK_INT(c.pos.y, 20);
        TF_CHECK_INT(c.freqs[2], 0);
        TF_CHECK_STR(c.tags[1], "");
        TF_CHECK_INT(c.pts[1].y, 20);

        memset(&v, 0, sizeof(v));
        STRUCT_DEFAULTS(t_vec, &v);
        TF_CHECK_INT((int)vec_size(&v.samples), 0);
        TF_CHECK_INT((int)v.samples.elem_size, (int)sizeof(int32_t));
        TF_CHECK_INT((int)vec_size(&v.points), 0);
        TF_CHECK_INT((int)v.points.elem_size, (int)sizeof(t_geo));

        memset(&g, 0, sizeof(g));
        STRUCT_DEFAULTS(t_bag, &g);
        TF_CHECK_INT((int)vec_size(&g.items), 0);
        TF_CHECK_INT((int)g.items.elem_size, (int)sizeof(t_item));

        STRUCT_FREE(t_dev, &d);
        STRUCT_FREE(t_cmp, &c);
        STRUCT_FREE(t_vec, &v);
        STRUCT_FREE(t_bag, &g);
    }
    tf_end();

    /*
     * struct -> var：验证标量、嵌套对象、定长数值数组、字符串数组、
     * 结构体数组都被转成对应 var 类型；断言 intent 是检查类型标签和取值。
     */
    tf_begin("struct/struct -> var");
    {
        t_dev d;
        t_cmp c;
        var_t v = { VAR_NONE };

        memset(&d, 0, sizeof(d));
        STRUCT_DEFAULTS(t_dev, &d);
        d.id = 7;
        d.enabled = false;
        d.temperature = 36.5f;
        libc_copy(d.name, sizeof(d.name), "sensor");
        libc_copy(d.sn, sizeof(d.sn), "SN123");

        STRUCT_TO_VAR(t_dev, &d, &v);
        TF_CHECK_INT(v.type, VAR_OBJECT);
        {
            const char *name;

            TF_CHECK_INT(var_object_get_int32(&v, "id"), 7);
            TF_CHECK(!var_object_get_bool(&v, "enabled"));
            TF_CHECK_NEAR(var_object_get_float32(&v, "temperature"), 36.5f,
                          1e-6);
            name = var_object_get_str(&v, "name");
            TF_CHECK_STR(name, "sensor");
        }
        var_free(&v);

        memset(&c, 0, sizeof(c));
        STRUCT_DEFAULTS(t_cmp, &c);
        c.pos.x = -3;
        c.pos.y = 4;
        c.freqs[0] = 100;
        libc_copy(c.tags[0], sizeof(c.tags[0]), "aa");
        c.pts[0].x = 7;
        c.pts[0].y = 8;

        v.type = VAR_NONE;
        STRUCT_TO_VAR(t_cmp, &c, &v);
        TF_CHECK_INT(v.type, VAR_OBJECT);
        {
            const var_t *pos = var_object_get(&v, "pos");
            const var_t *freqs = var_object_get(&v, "freqs");
            const var_t *tags = var_object_get(&v, "tags");
            const var_t *pts = var_object_get(&v, "pts");
            const var_t *p0;

            TF_CHECK(pos != NULL && pos->type == VAR_OBJECT);
            TF_CHECK_INT(var_object_get_int32(pos, "x"), -3);
            TF_CHECK(freqs != NULL && freqs->type == VAR_ARRAY);
            TF_CHECK_INT(var_array_size(freqs), 3);
            TF_CHECK_INT(var_array_get_uint16(freqs, 0), 100);
            TF_CHECK_STR(var_array_get_str(tags, 0), "aa");
            TF_CHECK_INT(var_array_size(pts), 2);
            p0 = var_array_get(pts, 0);
            TF_CHECK(p0 != NULL && p0->type == VAR_OBJECT);
            TF_CHECK_INT(var_object_get_int32(p0, "y"), 8);
        }
        var_free(&v);
        STRUCT_FREE(t_cmp, &c);
    }
    tf_end();

    /*
     * var -> struct 缺失字段：输入只含部分字段时，未出现的字段应回落到
     * 声明默认值（嵌套对象用子类型默认值、数组/字符串清零），而不是保留
     * 结构体原有内容。断言意图：锁定“部分 JSON 覆盖”语义。
     */
    tf_begin("struct/var -> struct 缺失字段回默认值");
    {
        t_dev d;
        t_cmp c;
        var_t v = { VAR_NONE };

        memset(&d, 0, sizeof(d));
        STRUCT_DEFAULTS(t_dev, &d);

        TF_CHECK(var_object_new(&v) != NULL);
        TF_CHECK(var_object_put_int32(&v, "id", 42));
        TF_CHECK(var_object_put_str(&v, "name", "abc"));

        STRUCT_FROM_VAR(t_dev, &d, &v);
        TF_CHECK_INT(d.id, 42);
        TF_CHECK_STR(d.name, "abc");
        TF_CHECK(d.enabled == true);
        TF_CHECK_NEAR(d.temperature, 25.0f, 1e-6);
        TF_CHECK_STR(d.sn, "SN0001");
        var_free(&v);

        /* 嵌套对象缺失 -> 子类型默认值 */
        memset(&c, 0, sizeof(c));
        STRUCT_DEFAULTS(t_cmp, &c);
        c.pos.x = 99;
        c.freqs[0] = 5;
        libc_copy(c.tags[0], sizeof(c.tags[0]), "zz");
        c.pts[0].x = 33;
        v.type = VAR_NONE;
        TF_CHECK(var_object_new(&v) != NULL);
        TF_CHECK(var_object_put_int32(&v, "id", 5));
        STRUCT_FROM_VAR(t_cmp, &c, &v);
        TF_CHECK_INT(c.id, 5);
        TF_CHECK_INT(c.pos.x, 10);          /* 缺失 -> t_geo 默认值 */
        TF_CHECK_INT(c.freqs[0], 0);        /* 缺失 -> 清零 */
        TF_CHECK_STR(c.tags[0], "");        /* 缺失 -> 空串 */
        TF_CHECK_INT(c.pts[0].x, 10);       /* 缺失 -> 子类型默认值 */
        var_free(&v);
        STRUCT_FREE(t_cmp, &c);
    }
    tf_end();

    /* JSON 往返：STRUCT_TO_JSON 生成文本，STRUCT_FROM_JSON 还原后逐字段比对。 */
    tf_begin("struct/JSON 往返");
    {
        t_dev d;
        t_dev in;
        char *json;

        memset(&d, 0, sizeof(d));
        STRUCT_DEFAULTS(t_dev, &d);
        d.id = 9;
        d.enabled = false;
        d.temperature = 12.25f;
        libc_copy(d.name, sizeof(d.name), "arm01");
        libc_copy(d.sn, sizeof(d.sn), "SN999");

        json = STRUCT_TO_JSON(t_dev, &d);
        TF_CHECK(json != NULL);
        if (json != NULL) {
            memset(&in, 0, sizeof(in));
            TF_CHECK(STRUCT_FROM_JSON(t_dev, &in, json, NULL, 0U));
            TF_CHECK_INT(in.id, 9);
            TF_CHECK(in.enabled == false);
            TF_CHECK_NEAR(in.temperature, 12.25f, 1e-6);
            TF_CHECK_STR(in.name, "arm01");
            TF_CHECK_STR(in.sn, "SN999");
            var_free_json(json);
        }
        STRUCT_FREE(t_dev, &d);
    }
    tf_end();

    /*
     * JSON 解析失败：宏封装必须整体失败并让字段回到默认值，
     * 不能留下半解析的脏数据。
     */
    tf_begin("struct/JSON 解析失败回默认");
    {
        t_dev d;

        memset(&d, 0, sizeof(d));
        d.id = 1;
        TF_CHECK(!STRUCT_FROM_JSON(t_dev, &d, "{bad json", NULL, 0U));
        TF_CHECK_INT(d.id, 0);
        TF_CHECK(d.enabled == true);
        TF_CHECK_NEAR(d.temperature, 25.0f, 1e-6);
        TF_CHECK_STR(d.name, "device");
        STRUCT_FREE(t_dev, &d);
    }
    tf_end();

    /*
     * 字符串截断：默认选项下超长输入被截到字段容量-1，并以 '\0' 结尾，
     * 未提供的字段保持默认值。
     */
    tf_begin("struct/JSON 字符串截断");
    {
        t_dev d;

        memset(&d, 0, sizeof(d));
        TF_CHECK(STRUCT_FROM_JSON(t_dev, &d,
                                  "{\"name\":\"abcdefghijklm\"}", NULL, 0U));
        TF_CHECK_STR(d.name, "abcdef");     /* char name[7] -> 最多 6 字符 */
        TF_CHECK_STR(d.sn, "SN0001");
        STRUCT_FREE(t_dev, &d);
    }
    tf_end();

    /*
     * 全类型往返：覆盖 bool/有符号/无符号各宽度/浮点/字符串，
     * 断言边界值与符号在 struct -> var -> struct 中保持不变。
     */
    tf_begin("struct/全类型往返");
    {
        t_all a;
        t_all b;
        var_t v = { VAR_NONE };

        memset(&a, 0, sizeof(a));
        a.b = true;
        a.u8 = 200;
        a.i8 = -100;
        a.u16 = 60000;
        a.i16 = -30000;
        a.u32 = 4000000000U;
        a.i32 = -2000000000;
        a.u64 = 1234567890123ULL;
        a.i64 = -1234567890123LL;
        a.f32 = -1.25f;
        a.f64 = 3.5;
        libc_copy(a.s, sizeof(a.s), "ok");

        STRUCT_TO_VAR(t_all, &a, &v);
        TF_CHECK_INT(v.type, VAR_OBJECT);

        memset(&b, 0, sizeof(b));
        STRUCT_FROM_VAR(t_all, &b, &v);
        TF_CHECK(b.b == a.b);
        TF_CHECK(b.u8 == a.u8);
        TF_CHECK(b.i8 == a.i8);
        TF_CHECK(b.u16 == a.u16);
        TF_CHECK(b.i16 == a.i16);
        TF_CHECK(b.u32 == a.u32);
        TF_CHECK(b.i32 == a.i32);
        TF_CHECK(b.u64 == a.u64);
        TF_CHECK(b.i64 == a.i64);
        TF_CHECK_NEAR(b.f32, a.f32, 1e-6);
        TF_CHECK_NEAR(b.f64, a.f64, 1e-12);
        TF_CHECK_STR(b.s, "ok");

        var_free(&v);
        STRUCT_FREE(t_all, &a);
        STRUCT_FREE(t_all, &b);
    }
    tf_end();

    /*
     * 复杂字段 JSON 往返：嵌套对象、定长数值数组、字符串数组、结构体数组
     * 都应保持元素顺序与内容。
     */
    tf_begin("struct/复杂字段 JSON 往返");
    {
        t_cmp a;
        t_cmp in;
        char *json;

        memset(&a, 0, sizeof(a));
        STRUCT_DEFAULTS(t_cmp, &a);
        a.id = 6;
        a.pos.x = 1;
        a.pos.y = 2;
        a.freqs[0] = 11;
        a.freqs[1] = 22;
        a.freqs[2] = 33;
        libc_copy(a.tags[0], sizeof(a.tags[0]), "t0");
        libc_copy(a.tags[1], sizeof(a.tags[1]), "t1");
        a.pts[0].x = 3;
        a.pts[0].y = 4;
        a.pts[1].x = 5;
        a.pts[1].y = 6;

        json = STRUCT_TO_JSON(t_cmp, &a);
        TF_CHECK(json != NULL);
        if (json != NULL) {
            memset(&in, 0, sizeof(in));
            TF_CHECK(STRUCT_FROM_JSON(t_cmp, &in, json, NULL, 0U));
            TF_CHECK_INT(in.id, 6);
            TF_CHECK_INT(in.pos.x, 1);
            TF_CHECK_INT(in.pos.y, 2);
            TF_CHECK_INT(in.freqs[2], 33);
            TF_CHECK_STR(in.tags[1], "t1");
            TF_CHECK_INT(in.pts[0].x, 3);
            TF_CHECK_INT(in.pts[1].y, 6);
            var_free_json(json);
        }
        STRUCT_FREE(t_cmp, &a);
    }
    tf_end();

    /*
     * 变长数组 vec：覆盖 var/JSON 往返、vec 元素个数与取值、结构体元素，
     * 以及 JSON "null" 元素被重建为 0 值元素（vec 已由 resize 清零）。
     */
    tf_begin("struct/变长数组 vec");
    {
        t_vec a;
        t_vec b;
        t_vec in;
        var_t v = { VAR_NONE };
        int32_t s0 = 11;
        int32_t s1 = 22;
        float g0 = 0.5f;
        t_geo geo = { 5, 6 };
        char *json;

        memset(&a, 0, sizeof(a));
        STRUCT_DEFAULTS(t_vec, &a);
        a.id = 8;
        (void)vec_push(&a.samples, &s0);
        (void)vec_push(&a.samples, &s1);
        (void)vec_push(&a.gains, &g0);
        (void)vec_push(&a.points, &geo);

        /* var 往返 */
        STRUCT_TO_VAR(t_vec, &a, &v);
        TF_CHECK_INT(v.type, VAR_OBJECT);
        memset(&b, 0, sizeof(b));
        STRUCT_FROM_VAR(t_vec, &b, &v);
        TF_CHECK_INT(b.id, 8);
        TF_CHECK_INT((int)vec_size(&b.samples), 2);
        TF_CHECK_INT(*(const int32_t *)vec_at(&b.samples, 1), 22);
        TF_CHECK_INT((int)vec_size(&b.gains), 1);
        TF_CHECK_NEAR(*(const float *)vec_at(&b.gains, 0), 0.5f, 1e-6);
        TF_CHECK_INT((int)vec_size(&b.points), 1);
        TF_CHECK_INT(((const t_geo *)vec_at(&b.points, 0))->y, 6);
        var_free(&v);

        /* JSON 往返 */
        json = STRUCT_TO_JSON(t_vec, &a);
        TF_CHECK(json != NULL);
        if (json != NULL) {
            memset(&in, 0, sizeof(in));
            TF_CHECK(STRUCT_FROM_JSON(t_vec, &in, json, NULL, 0U));
            TF_CHECK_INT((int)vec_size(&in.samples), 2);
            TF_CHECK_INT(*(const int32_t *)vec_at(&in.samples, 0), 11);
            TF_CHECK_INT((int)vec_size(&in.points), 1);
            TF_CHECK_INT(((const t_geo *)vec_at(&in.points, 0))->x, 5);
            var_free_json(json);
            STRUCT_FREE(t_vec, &in);
        }

        /* JSON 重建 + null 元素 */
        STRUCT_FREE(t_vec, &a);
        memset(&a, 0, sizeof(a));
        TF_CHECK(STRUCT_FROM_JSON(t_vec, &a,
                                  "{\"samples\":[1,null,3]}", NULL, 0U));
        TF_CHECK_INT((int)vec_size(&a.samples), 3);
        TF_CHECK_INT(*(const int32_t *)vec_at(&a.samples, 0), 1);
        TF_CHECK_INT(*(const int32_t *)vec_at(&a.samples, 1), 0);
        TF_CHECK_INT(*(const int32_t *)vec_at(&a.samples, 2), 3);
        STRUCT_FREE(t_vec, &a);
        STRUCT_FREE(t_vec, &b);
    }
    tf_end();

    /*
     * 变长结构体数组 vec_obj：元素内部再含 vec，验证嵌套动态数组的递归
     * 重建；缺失的内部数组应为空 vec 而非保留旧值。
     */
    tf_begin("struct/变长结构体数组 vec_obj");
    {
        t_bag g;
        t_bag in;
        var_t v = { VAR_NONE };
        char *json;

        memset(&g, 0, sizeof(g));
        TF_CHECK(STRUCT_FROM_JSON(t_bag, &g,
                                  "{\"items\":[{\"id\":1,\"values\":[10,20]},"
                                  "{\"id\":2}]}", NULL, 0U));
        TF_CHECK_INT((int)vec_size(&g.items), 2);
        {
            const t_item *e0 = (const t_item *)vec_at(&g.items, 0);
            const t_item *e1 = (const t_item *)vec_at(&g.items, 1);

            TF_CHECK_INT(e0->id, 1);
            TF_CHECK_INT((int)vec_size(&e0->values), 2);
            TF_CHECK_INT(*(const int32_t *)vec_at(&e0->values, 1), 20);
            TF_CHECK_INT(e1->id, 2);
            TF_CHECK_INT((int)vec_size(&e1->values), 0);
        }

        /* var 往返（嵌套 vec 递归处理） */
        STRUCT_TO_VAR(t_bag, &g, &v);
        TF_CHECK_INT(v.type, VAR_OBJECT);
        memset(&in, 0, sizeof(in));
        STRUCT_FROM_VAR(t_bag, &in, &v);
        TF_CHECK_INT((int)vec_size(&in.items), 2);
        TF_CHECK_INT(((const t_item *)vec_at(&in.items, 0))->id, 1);
        TF_CHECK_INT(
            (int)vec_size(&((const t_item *)vec_at(&in.items, 0))->values), 2);
        var_free(&v);
        STRUCT_FREE(t_bag, &in);

        /* JSON 往返 */
        json = STRUCT_TO_JSON(t_bag, &g);
        TF_CHECK(json != NULL);
        if (json != NULL) {
            memset(&in, 0, sizeof(in));
            TF_CHECK(STRUCT_FROM_JSON(t_bag, &in, json, NULL, 0U));
            TF_CHECK_INT((int)vec_size(&in.items), 2);
            TF_CHECK_INT(
                *(const int32_t *)vec_at(
                    &((const t_item *)vec_at(&in.items, 0))->values, 1), 20);
            var_free_json(json);
            STRUCT_FREE(t_bag, &in);
        }

        STRUCT_FREE(t_bag, &g);
    }
    tf_end();

    /* STRUCT_FREE 必须幂等：重复释放空 vec 不应崩溃或改变状态。 */
    tf_begin("struct/STRUCT_FREE 可重复调用");
    {
        t_vec v;

        memset(&v, 0, sizeof(v));
        STRUCT_DEFAULTS(t_vec, &v);
        STRUCT_FREE(t_vec, &v);
        STRUCT_FREE(t_vec, &v);
        TF_CHECK_INT((int)vec_size(&v.samples), 0);
    }
    tf_end();
}
