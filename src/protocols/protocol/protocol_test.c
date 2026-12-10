/*
 * protocol_test.c - 协议注册表单元测试
 *
 * 覆盖：注册（只存指针）/ 同名覆盖 / 注销 / 遍历、按名创建实例、
 *       内联转发接口、参数校验、reset。
 */

#include "test.h"
#include "common.h"
#include "protocol.h"
#include "libc/mem.h"

#include <string.h>

/* ---------------- 假协议 ---------------- */

static int s_ctx_alive;      /* create 成功次数 */
static int s_ctx_destroyed;  /* destroy 次数 */
static int s_last_addr;
static int s_last_reg;

static void *fake_create(stream_t *io, var_t *config)
{
    (void)io;
    (void)config;
    s_ctx_alive++;
    return calloc(1U, 8U);
}

static int fake_read(void *ctx, uint16_t address, uint16_t reg, uint16_t len,
                     void *out, uint16_t *out_len)
{
    (void)ctx;
    s_last_addr = (int)address;
    s_last_reg = (int)reg;
    if (out != NULL && len >= 2U) {
        ((uint8_t *)out)[0] = 0x12U;
        ((uint8_t *)out)[1] = 0x34U;
    }
    if (out_len != NULL) {
        *out_len = len;
    }
    return PROTOCOL_OK;
}

static int fake_write(void *ctx, uint16_t address, uint16_t reg, void *data,
                      uint16_t *len)
{
    (void)ctx;
    (void)address;
    (void)reg;
    (void)data;
    if (len != NULL) {
        *len = 2U;
    }
    return PROTOCOL_OK;
}

static int fake_decode(void *ctx, thing_model_t *model, void *data, uint16_t len,
                       var_t *obj)
{
    (void)ctx;
    (void)model;
    (void)data;
    (void)len;
    (void)obj;
    return PROTOCOL_OK;
}

static int fake_destroy(void *ctx)
{
    s_ctx_destroyed++;
    free(ctx);
    return PROTOCOL_OK;
}

static const protocol_t FAKE_PROTO = {
    "fake", "1.0",
    fake_create, fake_read, fake_write,
    fake_decode, NULL,                      /* encode 未实现 */
    fake_destroy, NULL                      /* normalize 未实现 */
};

static const protocol_t FAKE_PROTO_V2 = {
    "fake", "2.0",
    fake_create, fake_read, fake_write,
    fake_decode, NULL,
    fake_destroy, NULL
};

/* ---------------- 测试入口 ---------------- */

void ut_protocol(void)
{
    const protocol_t *p;
    void *ctx;
    uint8_t buf[4];
    uint16_t len;
    protocol_t bad;

    protocol_reset();

    /* ---------------- 注册 / 查找 / 遍历 ---------------- */
    tf_begin("protocol/注册表");

    TF_CHECK_INT(protocol_register(NULL), PROTOCOL_ERR_PARAM);

    memset(&bad, 0, sizeof(bad));
    TF_CHECK_INT(protocol_register(&bad), PROTOCOL_ERR_PARAM);   /* 无名字 */

    bad.name = "nofactory";
    TF_CHECK_INT(protocol_register(&bad), PROTOCOL_ERR_PARAM);   /* 无 create */

    TF_CHECK_INT(protocol_count(), 0U);
    TF_CHECK_INT(protocol_register(&FAKE_PROTO), PROTOCOL_OK);
    TF_CHECK_INT(protocol_count(), 1U);

    /* 只存指针：查到的就是注册时那块内存 */
    p = protocol_find("fake");
    TF_CHECK(p == &FAKE_PROTO);
    TF_CHECK_INT(strcmp(p->name, "fake"), 0);
    TF_CHECK_INT(strcmp(p->version, "1.0"), 0);
    TF_CHECK(protocol_find("nope") == NULL);
    TF_CHECK(protocol_find(NULL) == NULL);


    /* 同名覆盖：数量不变，指向新描述 */
    TF_CHECK_INT(protocol_register(&FAKE_PROTO_V2), PROTOCOL_OK);
    TF_CHECK_INT(protocol_count(), 1U);
    TF_CHECK(protocol_find("fake") == &FAKE_PROTO_V2);
    TF_CHECK_INT(strcmp(protocol_find("fake")->version, "2.0"), 0);

    TF_CHECK_INT(protocol_unregister("nope"), PROTOCOL_ERR_NOENT);
    TF_CHECK_INT(protocol_unregister(NULL), PROTOCOL_ERR_PARAM);

    tf_end();

    /* ---------------- 创建实例 / 内联转发 / 销毁 ---------------- */
    tf_begin("protocol/实例");

    s_ctx_alive = 0;
    s_ctx_destroyed = 0;

    ctx = protocol_create("fake", NULL, NULL);
    TF_CHECK(ctx != NULL);
    TF_CHECK_INT(s_ctx_alive, 1);

    /* read：转发到协议并带出数据 */
    memset(buf, 0, sizeof(buf));
    len = 0U;
    TF_CHECK_INT(protocol_read(p, ctx, 0x0021U, 3U, 2U, buf, &len), PROTOCOL_OK);
    TF_CHECK_INT(len, 2U);
    TF_CHECK_INT(buf[0], 0x12);
    TF_CHECK_INT(buf[1], 0x34);
    TF_CHECK_INT(s_last_addr, 0x21);
    TF_CHECK_INT(s_last_reg, 3);

    /* write：协议更新实际长度 */
    len = 0U;
    TF_CHECK_INT(protocol_write(p, ctx, 1U, 0U, buf, &len), PROTOCOL_OK);
    TF_CHECK_INT(len, 2U);

    /* decode 已实现 / encode 未实现（内联转发不判空，由协议自己决定） */
    TF_CHECK_INT(protocol_decode(p, ctx, NULL, buf, 2U, NULL), PROTOCOL_OK);

    TF_CHECK_INT(protocol_destroy(p, ctx), PROTOCOL_OK);
    TF_CHECK_INT(s_ctx_destroyed, 1);

    /* 未注册返回 NULL */
    TF_CHECK(protocol_create("nope", NULL, NULL) == NULL);
    TF_CHECK(protocol_create(NULL, NULL, NULL) == NULL);

    tf_end();

    /* ---------------- 注销后不可再创建 ---------------- */
    tf_begin("protocol/注销");

    TF_CHECK_INT(protocol_unregister("fake"), PROTOCOL_OK);
    TF_CHECK_INT(protocol_count(), 0U);
    TF_CHECK(protocol_find("fake") == NULL);
    TF_CHECK(protocol_create("fake", NULL, NULL) == NULL);

    protocol_reset();                              /* 幂等 */
    TF_CHECK_INT(protocol_count(), 0U);

    tf_end();
}
