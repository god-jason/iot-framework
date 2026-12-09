/*
 * var_test.c - 通用值容器测试
 *
 * 覆盖空值、各类型读写、类型不匹配、引用类型 NULL 清空、
 * 类型转换（var_to_xxx）、空指针安全与递归释放。
 */

#include "test.h"
#include "var.h"
#include "ros_mem.h"

/* 数组遍历：首个元素即停止 */
static bool cb_stop_first(uint32_t index, const var_t *elem, void *ctx)
{
    int *count = (int *)ctx;

    (void)index;
    (void)elem;
    (*count)++;
    return false;
}

void ut_var(void)
{
    var_t v;
    vec_t arr;
    map_t obj;
    bool b = false;
    int8_t i8 = 0;
    int16_t i16 = 0;
    int32_t i32 = 0;
    uint32_t u32 = 0;
    int64_t i64 = 0;
    uint64_t u64 = 0;
    float f32 = 0.0f;
    char text[24];

    memset(&arr, 0, sizeof(arr));
    memset(&obj, 0, sizeof(obj));

    tf_begin("var/空值");
    var_init(&v);
    TF_CHECK(v.type == VAR_NONE);
    TF_CHECK(var_is_none(&v));
    TF_CHECK(var_is_none(NULL));
    TF_CHECK(v.type != VAR_INT32);
    tf_end();

    tf_begin("var/布尔");
    var_set_bool(&v, true);
    TF_CHECK(v.type == VAR_BOOL);
    TF_CHECK(var_get_bool(&v));
    TF_CHECK(v.type != VAR_INT32);              /* 类型不匹配 */
    tf_end();

    tf_begin("var/整数");
    var_set_int8(&v, -8);
    TF_CHECK_INT(var_get_int8(&v), -8);
    var_set_uint8(&v, 200);
    TF_CHECK_INT(var_get_uint8(&v), 200);
    var_set_int16(&v, -1600);
    TF_CHECK_INT(var_get_int16(&v), -1600);
    var_set_uint16(&v, 60000);
    TF_CHECK_INT(var_get_uint16(&v), 60000);
    var_set_int32(&v, -123456);
    TF_CHECK(v.type == VAR_INT32);
    TF_CHECK_INT(var_get_int32(&v), -123456);
    TF_CHECK(v.type != VAR_FLOAT32);
    var_set_uint32(&v, 4000000000U);
    TF_CHECK(var_get_uint32(&v) == 4000000000U);
    var_set_int64(&v, -1234567890123LL);
    TF_CHECK(var_get_int64(&v) == -1234567890123LL);
    var_set_uint64(&v, 12345678901234567890ULL);
    TF_CHECK(var_get_uint64(&v) == 12345678901234567890ULL);
    tf_end();

    tf_begin("var/浮点");
    var_set_float32(&v, 3.5f);
    TF_CHECK(v.type == VAR_FLOAT32);
    TF_CHECK_NEAR(var_get_float32(&v), 3.5, 0.0001);
    TF_CHECK(v.type != VAR_INT32);
    var_set_float64(&v, 3.25);
    TF_CHECK(v.type == VAR_FLOAT64);
    TF_CHECK_NEAR(var_get_float64(&v), 3.25, 0.000001);
    tf_end();

    tf_begin("var/字符串");
    var_set_string(&v, "hello");
    TF_CHECK(v.type == VAR_STRING);
    TF_CHECK_STR(var_get_string(&v), "hello");
    TF_CHECK(v.type != VAR_BOOL);
    var_init(&v);
    TF_CHECK(var_is_none(&v));
    tf_end();

    tf_begin("var/数组");
    var_set_array(&v, &arr);
    TF_CHECK(v.type == VAR_ARRAY);
    TF_CHECK(var_get_array(&v) == &arr);
    TF_CHECK(v.type != VAR_OBJECT);
    TF_CHECK(v.type != VAR_INT32);
    var_init(&v);
    TF_CHECK(var_is_none(&v));
    tf_end();

    tf_begin("var/对象");
    var_set_object(&v, &obj);
    TF_CHECK(v.type == VAR_OBJECT);
    TF_CHECK(var_get_object(&v) == &obj);
    TF_CHECK(v.type != VAR_ARRAY);
    TF_CHECK(v.type != VAR_STRING);
    var_init(&v);
    TF_CHECK(var_is_none(&v));
    tf_end();

    tf_begin("var/类型转换");
    var_set_int32(&v, 300);
    TF_CHECK(var_to_int16(&v, &i16) && i16 == 300);
    TF_CHECK(!var_to_int8(&v, &i8));            /* 越界 */
    TF_CHECK(var_to_float32(&v, &f32) && f32 == 300.0f);
    TF_CHECK(var_to_string(&v, text, sizeof(text)));
    TF_CHECK_STR(text, "300");

    var_set_int32(&v, -1);
    TF_CHECK(!var_to_uint32(&v, &u32));         /* 负数不能转无符号 */

    var_set_float32(&v, 2.9f);
    TF_CHECK(var_to_int32(&v, &i32) && i32 == 2);  /* 向零截断 */

    var_set_string(&v, "123");
    TF_CHECK(var_to_int32(&v, &i32) && i32 == 123);
    var_set_string(&v, "0x7B");
    TF_CHECK(var_to_int32(&v, &i32) && i32 == 123);
    var_set_string(&v, "H0012");
    TF_CHECK(var_to_int32(&v, &i32) && i32 == 12);
    var_set_string(&v, " -12 ");
    TF_CHECK(var_to_int32(&v, &i32) && i32 == -12);
    var_set_string(&v, "-0x10");
    TF_CHECK(!var_to_int32(&v, &i32));          /* 十六进制不接受符号 */
    var_set_string(&v, "12abc");
    TF_CHECK(!var_to_int32(&v, &i32));
    var_set_string(&v, "-1");
    TF_CHECK(!var_to_uint32(&v, &u32));
    var_set_string(&v, "-9223372036854775808");
    TF_CHECK(var_to_int64(&v, &i64) && i64 == INT64_MIN);
    var_set_string(&v, "true");
    TF_CHECK(var_to_bool(&v, &b) && b);
    var_set_string(&v, "0");
    TF_CHECK(var_to_bool(&v, &b) && !b);

    var_set_uint64(&v, 9000000000ULL);
    TF_CHECK(var_to_int64(&v, &i64) && i64 == 9000000000LL);
    var_set_int64(&v, -5);
    TF_CHECK(!var_to_uint64(&v, &u64));
    tf_end();

    tf_begin("var/引用与转换的空指针处理");
    TF_CHECK(var_is_none(NULL));
    TF_CHECK(!var_to_int32(NULL, &i32));
    var_free(NULL);
    tf_end();

    tf_begin("var/递归释放");
    var_set_string(&v, "borrowed");
    var_free(&v);                               /* 字符串借用，不释放 */
    TF_CHECK(var_is_none(&v));

    /* ARRAY：容器与元素由 ros_mem 分配 */
    {
        vec_t *heap_arr = (vec_t *)ros_mem_malloc(sizeof(vec_t));
        var_t *items = (var_t *)ros_mem_malloc(sizeof(var_t) * 2U);

        TF_CHECK(heap_arr != NULL && items != NULL);
        if (heap_arr != NULL && items != NULL) {
            memset(heap_arr, 0, sizeof(*heap_arr));
            memset(items, 0, sizeof(var_t) * 2U);
            var_set_int32(&items[0], 1);
            var_set_string(&items[1], "x");
            heap_arr->data = (uint8_t *)items;
            heap_arr->elem_size = (uint32_t)sizeof(var_t);
            heap_arr->len = 2U;
            heap_arr->cap = 2U;
            var_set_array(&v, heap_arr);
            var_free(&v);
            TF_CHECK(var_is_none(&v));
        }
    }

    /* OBJECT：容器由 ros_mem 分配 */
    {
        map_t *heap_obj = (map_t *)ros_mem_malloc(sizeof(map_t));

        TF_CHECK(heap_obj != NULL);
        if (heap_obj != NULL) {
            memset(heap_obj, 0, sizeof(*heap_obj));
            var_set_object(&v, heap_obj);
            var_free(&v);
            TF_CHECK(var_is_none(&v));
        }
    }
    tf_end();

    tf_begin("var/安全访问与就地更新");
    var_init(&v);
    TF_CHECK(var_object_new(&v) != NULL);
    TF_CHECK(var_object_put_int32(&v, "n", 1));
    TF_CHECK_INT(var_object_get_int32_or(&v, "n", -1), 1);
    TF_CHECK_INT(var_object_get_int32_or(&v, "missing", -1), -1);
    {
        const var_t *slot = var_object_get(&v, "n");
        var_t nv;

        var_set_int32(&nv, 42);
        TF_CHECK(var_object_update(&v, "n", &nv));
        TF_CHECK(var_object_get(&v, "n") == slot);   /* 原地更新，不重新分配 */
        TF_CHECK_INT(var_object_get_int32(&v, "n"), 42);
    }
    var_free(&v);
    tf_end();

    tf_begin("var/值转移 take");
    var_init(&v);
    TF_CHECK(var_object_new(&v) != NULL);
    {
        var_t val;

        var_set_int32(&val, 7);
        TF_CHECK(var_object_take(&v, "k", &val));
        TF_CHECK(val.type == VAR_NONE);             /* 所有权已转移 */
        TF_CHECK_INT(var_object_get_int32(&v, "k"), 7);
    }
    var_free(&v);

    var_init(&v);
    TF_CHECK(var_array_new(&v) != NULL);
    {
        var_t val;

        var_set_float32(&val, 1.5f);
        TF_CHECK(var_array_take(&v, &val));
        TF_CHECK(val.type == VAR_NONE);
        TF_CHECK_INT((int)var_array_size(&v), 1);
    }
    var_free(&v);
    tf_end();

    tf_begin("var/字符串私有克隆");
    {
        char arena[32];
        uint32_t used = 0U;
        var_t src;
        var_t dst;

        var_init(&src);
        var_init(&dst);
        var_set_string(&src, "hello");
        TF_CHECK(var_clone_text(&src, &dst, arena, sizeof(arena), &used));
        TF_CHECK(dst.type == VAR_STRING);
        TF_CHECK_STR(dst.value.s, "hello");
        TF_CHECK(dst.value.s != src.value.s);       /* 指向 arena 的副本 */
        var_free(&dst);
    }
    tf_end();

    tf_begin("var/foreach_ex 停止标志");
    {
        bool stopped = false;
        int count = 0;

        var_init(&v);
        TF_CHECK(var_array_new(&v) != NULL);
        (void)var_array_push_int32(&v, 1);
        (void)var_array_push_int32(&v, 2);
        TF_CHECK(!var_array_foreach_ex(&v, cb_stop_first, &count, &stopped));
        TF_CHECK(stopped);
        TF_CHECK_INT(count, 1);
        var_free(&v);
    }
    tf_end();

    tf_begin("var/字符串转 double 精度");
    var_set_string(&v, "0.123456789012345");
    {
        double d = 0.0;

        TF_CHECK(var_to_float64(&v, &d));
        TF_CHECK(d > 0.1234567890123 && d < 0.1234567890124);
    }
    tf_end();

    tf_begin("var/浮点转文本");
    {
        char fb[32];

        var_set_float32(&v, 3.25f);
        TF_CHECK(var_to_string(&v, fb, sizeof(fb)));
        TF_CHECK(fb[0] != '\0');
    }
    tf_end();
}
