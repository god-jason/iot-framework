/*
 * struct_flatten_test.c - struct_flatten 扁平化 / 还原单元测试
 *
 * 覆盖：标量、字符串、嵌套结构体、定长数组、结构体数组、
 *       变长数组（vec）、变长结构体数组（vec_obj，元素内再含 vec）、
 *       长度计算、往返一致性、容量不足与截断错误。
 */

#include "test.h"
#include "struct.h"
#include "struct_flatten.h"

/* ============================== 测试用类型 ============================== */

#define T_GEO_CFG(X) \
    X(int32, x, 0) \
    X(int32, y, 0)

STRUCT_DEFINE(t_geo, T_GEO_CFG)

#define T_IT_CFG(X) \
    X(int32, v, 0) \
    X(vec,   list, int32)

STRUCT_DEFINE(t_it, T_IT_CFG)

#define T_FX_CFG(X) \
    X(int32,  id, 0) \
    X(string, name, "fx", 8) \
    X(vec,    samples, int32) \
    X(obj,    pos, t_geo) \
    X(arr,    fixed, uint16, 2) \
    X(arr_obj, pts, t_geo, 2) \
    X(vec_obj, items, t_it)

STRUCT_DEFINE(t_fx, T_FX_CFG)

/* ============================== 测试 ============================== */

void ut_flatten(void)
{
    tf_begin("flatten/含 vec 结构体往返");
    {
        t_fx a;
        t_fx b;
        uint8_t buf[256];
        uint8_t buf2[256];
        uint32_t size = 0U;
        int n;
        int n2;
        int32_t s0 = 1;
        int32_t s1 = 2;
        int32_t s2 = 3;
        int32_t l0 = 4;
        int32_t l1 = 5;
        t_it it;
        t_it it2;

        memset(&a, 0, sizeof(a));
        STRUCT_DEFAULTS(t_fx, &a);
        a.id = 1;
        libc_copy(a.name, sizeof(a.name), "fx");
        (void)vec_push(&a.samples, &s0);
        (void)vec_push(&a.samples, &s1);
        (void)vec_push(&a.samples, &s2);
        a.pos.x = 10;
        a.pos.y = 20;
        a.fixed[0] = 5;
        a.fixed[1] = 6;
        a.pts[0].x = 7;
        a.pts[0].y = 8;
        a.pts[1].x = 9;
        a.pts[1].y = 10;

        memset(&it, 0, sizeof(it));
        STRUCT_DEFAULTS(t_it, &it);
        it.v = 7;
        (void)vec_push(&it.list, &l0);
        (void)vec_push(&it.list, &l1);
        (void)vec_push(&a.items, &it);      /* 所有权转移到 a.items */

        memset(&it2, 0, sizeof(it2));
        STRUCT_DEFAULTS(t_it, &it2);
        it2.v = 8;
        (void)vec_push(&a.items, &it2);

        /* 长度：4 + 8 + (2+12) + 8 + 4 + 16 + (2 + 14 + 6) = 76 */
        TF_CHECK_INT(struct_flatten_size(t_fx_desc(), &a, &size), ST_OK);
        TF_CHECK_INT((int)size, 76);

        n = struct_flatten(t_fx_desc(), &a, buf, sizeof(buf));
        TF_CHECK_INT(n, 76);
        TF_CHECK_INT((int)size, n);

        memset(&b, 0, sizeof(b));
        n2 = struct_unflatten(t_fx_desc(), &b, buf, (uint32_t)n);
        TF_CHECK_INT(n2, n);

        TF_CHECK_INT(b.id, 1);
        TF_CHECK_STR(b.name, "fx");
        TF_CHECK_INT((int)vec_size(&b.samples), 3);
        TF_CHECK_INT(*(const int32_t *)vec_at(&b.samples, 2), 3);
        TF_CHECK_INT(b.pos.x, 10);
        TF_CHECK_INT(b.pos.y, 20);
        TF_CHECK_INT(b.fixed[1], 6);
        TF_CHECK_INT(b.pts[1].x, 9);
        TF_CHECK_INT(b.pts[1].y, 10);
        TF_CHECK_INT((int)vec_size(&b.items), 2);
        {
            const t_it *e0 = (const t_it *)vec_at(&b.items, 0);
            const t_it *e1 = (const t_it *)vec_at(&b.items, 1);

            TF_CHECK_INT(e0->v, 7);
            TF_CHECK_INT((int)vec_size(&e0->list), 2);
            TF_CHECK_INT(*(const int32_t *)vec_at(&e0->list, 1), 5);
            TF_CHECK_INT(e1->v, 8);
            TF_CHECK_INT((int)vec_size(&e1->list), 0);
        }

        /* 还原后再扁平化，字节应完全一致 */
        n2 = struct_flatten(t_fx_desc(), &b, buf2, sizeof(buf2));
        TF_CHECK_INT(n2, n);
        TF_CHECK_MEM(buf2, buf, (size_t)n);

        STRUCT_FREE(t_fx, &a);
        STRUCT_FREE(t_fx, &b);
    }
    tf_end();

    tf_begin("flatten/空变长字段");
    {
        t_fx a;
        t_fx b;
        uint8_t buf[128];
        uint32_t size = 0U;
        int n;

        memset(&a, 0, sizeof(a));
        STRUCT_DEFAULTS(t_fx, &a);

        /* 4 + 8 + 2(samples) + 8 + 4 + 16 + 2(items) = 44 */
        TF_CHECK_INT(struct_flatten_size(t_fx_desc(), &a, &size), ST_OK);
        TF_CHECK_INT((int)size, 44);

        n = struct_flatten(t_fx_desc(), &a, buf, sizeof(buf));
        TF_CHECK_INT(n, 44);

        memset(&b, 0, sizeof(b));
        TF_CHECK_INT(struct_unflatten(t_fx_desc(), &b, buf, (uint32_t)n), n);
        TF_CHECK_INT((int)vec_size(&b.samples), 0);
        TF_CHECK_INT((int)vec_size(&b.items), 0);

        STRUCT_FREE(t_fx, &a);
        STRUCT_FREE(t_fx, &b);
    }
    tf_end();

    tf_begin("flatten/错误处理");
    {
        t_fx a;
        t_fx b;
        uint8_t buf[128];
        int n;

        memset(&a, 0, sizeof(a));
        STRUCT_DEFAULTS(t_fx, &a);
        n = struct_flatten(t_fx_desc(), &a, buf, sizeof(buf));
        TF_CHECK_INT(n, 44);

        TF_CHECK_INT(struct_flatten(t_fx_desc(), &a, buf, 10U),
                     ST_ERR_RANGE);
        TF_CHECK_INT(struct_flatten(t_fx_desc(), NULL, buf, sizeof(buf)),
                     ST_ERR_PARAM);
        TF_CHECK_INT(struct_flatten(NULL, &a, buf, sizeof(buf)),
                     ST_ERR_PARAM);
        TF_CHECK_INT(struct_flatten(t_fx_desc(), &a, NULL, sizeof(buf)),
                     ST_ERR_PARAM);
        TF_CHECK_INT(struct_flatten_size(NULL, &a, &(uint32_t){ 0U }),
                     ST_ERR_PARAM);

        /* 截断 / 尾部多余字节 */
        memset(&b, 0, sizeof(b));
        TF_CHECK_INT(struct_unflatten(t_fx_desc(), &b, buf, (uint32_t)n - 1U),
                     ST_ERR_PARSE);
        STRUCT_FREE(t_fx, &b);

        memset(&b, 0, sizeof(b));
        buf[n] = 0xEE;
        TF_CHECK_INT(struct_unflatten(t_fx_desc(), &b, buf, (uint32_t)n + 1U),
                     ST_ERR_PARSE);
        STRUCT_FREE(t_fx, &b);

        TF_CHECK_INT(struct_unflatten(t_fx_desc(), NULL, buf, (uint32_t)n),
                     ST_ERR_PARAM);
        TF_CHECK_INT(struct_unflatten(t_fx_desc(), &b, NULL, (uint32_t)n),
                     ST_ERR_PARAM);

        STRUCT_FREE(t_fx, &a);
    }
    tf_end();
}
