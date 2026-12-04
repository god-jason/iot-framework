/*
 * gateway_test.c - 网关单元测试（不依赖网络/硬件）
 *
 * 用 fake 协议验证：
 *   gateway_master_create / attach / load / poll / read / write
 *   设备值表、物模型注册、上报组包
 */

#include "test.h"
#include "gateway.h"
#include "protocol.h"
#include "modbus_decode.h"
#include "thing.h"

#include "ros.h"
#include "strings.h"
#include "var.h"

#include <string.h>
#include <stdio.h>

static const char S_MODEL1[] =
    "{"
    "\"protocol\":\"modbus\","
    "\"properties\":["
    "{\"key\":\"temperature\",\"register_type\":\"holding_register\","
    "\"address\":\"0\",\"format\":\"int16\",\"rate\":0.1},"
    "{\"key\":\"humidity\",\"register_type\":\"holding_register\","
    "\"address\":\"1\",\"format\":\"uint16\",\"rate\":0.1},"
    "{\"key\":\"voltage\",\"register_type\":\"holding_register\","
    "\"address\":\"2\",\"format\":\"float32\",\"little_endian\":1},"
    "{\"key\":\"relay\",\"register_type\":\"holding_register\","
    "\"address\":\"0\",\"format\":\"uint16\",\"bit\":2}"
    "]}";

static const char S_MODEL2[] =
    "{"
    "\"properties\":["
    "{\"key\":\"a\",\"register_type\":\"input_register\","
    "\"address\":\"10\",\"format\":\"uint16\"},"
    "{\"key\":\"b\",\"register_type\":\"input_register\","
    "\"address\":\"11\",\"format\":\"uint16\",\"correct\":5},"
    "{\"key\":\"c\",\"register_type\":\"holding_register\","
    "\"address\":\"20\",\"format\":\"bcd\"}"
    "]}";

/* ============================== fake 协议 ============================== */

static uint16_t       s_regs[32];
static uint8_t        s_bits[8];

static void *fake_create(stream_t *io, var_t *config)
{
    (void)io;
    (void)config;
    return (void *)1;
}

static int fake_read(void *ctx, uint16_t address, uint16_t reg, uint16_t len,
                     void *out, uint16_t *out_len)
{
    (void)ctx;
    if (reg == THING_REG_COIL || reg == THING_REG_DISCRETE) {
        uint32_t bytes = (len + 7U) / 8U;

        if (address + bytes > sizeof(s_bits)) {
            return PROTOCOL_ERR_PARAM;
        }
        memcpy(out, &s_bits[address], bytes);
        if (out_len != NULL) {
            *out_len = (uint16_t)bytes;
        }
        return PROTOCOL_OK;
    }
    if ((uint32_t)address + len > (uint32_t)(sizeof(s_regs) / sizeof(s_regs[0]))) {
        return PROTOCOL_ERR_PARAM;
    }
    memcpy(out, &s_regs[address], (size_t)len * sizeof(uint16_t));
    if (out_len != NULL) {
        *out_len = (uint16_t)(len * 2U);
    }
    return PROTOCOL_OK;
}

static int fake_write(void *ctx, uint16_t address, uint16_t reg, void *data,
                      uint16_t *len)
{
    (void)ctx;
    if (reg != THING_REG_HOLDING || data == NULL || len == NULL) {
        return PROTOCOL_ERR_NOTSUP;
    }
    if ((uint32_t)address + (*len / 2U) >
        (uint32_t)(sizeof(s_regs) / sizeof(s_regs[0]))) {
        return PROTOCOL_ERR_PARAM;
    }
    memcpy(&s_regs[address], data, *len);
    return PROTOCOL_OK;
}

static int fake_destroy(void *ctx)
{
    (void)ctx;
    return PROTOCOL_OK;
}

static int fake_normalize(thing_model_t *model)
{
    uint32_t i;

    if (model == NULL || model->id[0] == '\0') {
        return PROTOCOL_ERR_PARAM;
    }
    if (model->pollers.elem_size == 0U &&
        vec_init(&model->pollers, (uint32_t)sizeof(thing_poller_t), 4U) != 0) {
        return PROTOCOL_ERR_NOMEM;
    }
    vec_clear(&model->pollers);
    for (i = 0U; i < vec_size(&model->properties); i++) {
        thing_property_t *p =
            (thing_property_t *)vec_at(&model->properties, i);
        thing_poller_t pl;

        pl.reg = (uint16_t)p->register_type;
        pl.addr = p->address;
        pl.len = (p->register_type == THING_REG_COIL ||
                  p->register_type == THING_REG_DISCRETE)
                     ? 1U
                     : modbus_fmt_regs((uint8_t)p->format);
        p->poller = (uint16_t)i;
        if (vec_push(&model->pollers, &pl) != 0) {
            return PROTOCOL_ERR_NOMEM;
        }
    }
    return PROTOCOL_OK;
}

static const protocol_t FAKE_PROTO = {
    "fake", "1.0",
    fake_create, fake_read, fake_write,
    NULL, NULL,
    fake_destroy,
    fake_normalize
};

/* ============================== 初始化 ============================== */

static thing_model_t s_model1;
static thing_model_t s_model2;
static gateway_master_t *s_master;

static void load_all(void)
{
    device_t d;
    vec_t devices;
    gateway_config_t cfg;

    protocol_reset();
    TF_CHECK_INT(protocol_register(&FAKE_PROTO), PROTOCOL_OK);
    thing_model_reset();

    memset(&s_model1, 0, sizeof(s_model1));
    TF_CHECK_INT(thing_model_from_json_text(&s_model1, "1", S_MODEL1), 0);
    TF_CHECK_INT(thing_model_register(&s_model1), 0);

    memset(&s_model2, 0, sizeof(s_model2));
    TF_CHECK_INT(thing_model_from_json_text(&s_model2, "2", S_MODEL2), 0);
    TF_CHECK_INT(thing_model_register(&s_model2), 0);

    memset(&cfg, 0, sizeof(cfg));
    cfg.dir = "/gw";
    (void)gateway_init(&cfg);
    gateway_set_report_period(30000U);
    gateway_set_report_max_points(2U);

    s_master = gateway_master_create(NULL, "fake", NULL);
    TF_CHECK(s_master != NULL);

    TF_CHECK_INT(vec_init(&devices, (uint32_t)sizeof(device_t), 2U), 0);

    memset(&d, 0, sizeof(d));
    str_copy(d.id, sizeof(d.id), "dev-1");
    str_copy(d.product_id, sizeof(d.product_id), "1");
    d.address = 1U;
    d.interval = 1000U;
    TF_CHECK_INT(vec_push(&devices, &d), 0);

    memset(&d, 0, sizeof(d));
    str_copy(d.id, sizeof(d.id), "dev-2");
    str_copy(d.product_id, sizeof(d.product_id), "2");
    d.address = 2U;
    d.interval = 2000U;
    TF_CHECK_INT(vec_push(&devices, &d), 0);

    TF_CHECK_INT(gateway_dev_load(&devices), GATEWAY_OK);
    vec_deinit(&devices);
}

static void free_all(void)
{
    gateway_master_reset();
    thing_model_reset();
    STRUCT_FREE(thing_model_t, &s_model1);
    STRUCT_FREE(thing_model_t, &s_model2);
    protocol_reset();
}

/* ============================== 测试 ============================== */

void ut_gateway(void)
{
    gateway_dev_t *d1;
    gateway_dev_t *d2;
    var_t v;
    char buf[256];
    int n;

    /* ------------------------------ 挂载 ------------------------------ */
    tf_begin("gateway/attach");

    load_all();
    TF_CHECK_INT(gateway_master_count(), 1U);
    TF_CHECK(gateway_master_at(0U) == s_master);
    TF_CHECK_INT(vec_size(&s_master->devs), 2U);

    d1 = gateway_dev_find(s_master, "dev-1");
    TF_CHECK(d1 != NULL);
    TF_CHECK_INT(d1->base.address, 1);
    TF_CHECK_INT(d1->base.interval, 1000);
    TF_CHECK_STR(d1->base.product_id, "1");
    TF_CHECK(d1->model == &s_model1);
    TF_CHECK_INT(d1->value_count, 4);
    TF_CHECK_INT(gateway_dev_value(d1, "temperature")->qual, VALUE_Q_NOT_INIT);

    d2 = gateway_dev_find(s_master, "dev-2");
    TF_CHECK(d2 != NULL);
    TF_CHECK_INT(d2->base.address, 2);
    TF_CHECK(d2->model == &s_model2);
    TF_CHECK_INT(d2->value_count, 3);

    tf_end();

    /* ------------------------------ 轮询 ------------------------------ */
    tf_begin("gateway/poll");

    memset(s_regs, 0, sizeof(s_regs));
    s_regs[0] = 255U;
    s_regs[1] = 623U;
    {
        float f = 220.5f;
        uint32_t u;

        memcpy(&u, &f, sizeof(u));
        s_regs[2] = (uint16_t)(u & 0xFFFFU);
        s_regs[3] = (uint16_t)(u >> 16);
    }

    TF_CHECK_INT(gateway_dev_poll(d1), GATEWAY_OK);
    TF_CHECK(d1->online);
    {
        value_t *val = gateway_dev_value(d1, "temperature");

        TF_CHECK(val != NULL);
        TF_CHECK_INT(val->qual, VALUE_Q_GOOD);
        TF_CHECK(val->value.type == VAR_INT32 || val->value.type == VAR_FLOAT32);
        TF_CHECK(val->dirty);

        val = gateway_dev_value(d1, "humidity");
        TF_CHECK_INT(val->value.value.i32, 62);
        val = gateway_dev_value(d1, "voltage");
        TF_CHECK((val->value.value.f32 > 220.4f) &&
                 (val->value.value.f32 < 220.6f));
        val = gateway_dev_value(d1, "relay");
        TF_CHECK_INT((int)val->value.value.i32, 1);
    }

    tf_end();

    /* ------------------------------ 单属性读写 ------------------------------ */
    tf_begin("gateway/read-write");

    memset(&v, 0, sizeof(v));
    TF_CHECK_INT(gateway_dev_read(d1, "temperature", &v), GATEWAY_OK);
    TF_CHECK(v.type == VAR_INT32 || v.type == VAR_FLOAT32);

    var_set_int32(&v, 0);
    TF_CHECK_INT(gateway_dev_write(d1, "relay", &v), GATEWAY_OK);
    TF_CHECK_INT(s_regs[0], 253);              /* 只清 bit1，其它位保留 */
    var_set_int32(&v, 1);
    TF_CHECK_INT(gateway_dev_write(d1, "relay", &v), GATEWAY_OK);
    TF_CHECK_INT(s_regs[0], 255);

    TF_CHECK_INT(gateway_dev_read(d1, "nope", &v), GATEWAY_ERR_NODEV);

    tf_end();

    /* ------------------------------ 上报组包 ------------------------------ */
    tf_begin("gateway/report-json");

    gateway_mark_dirty(NULL, true);
    gateway_set_report_max_points(4U);
    n = gateway_uplink_build_json(d1, false, buf, sizeof(buf));
    TF_CHECK(n > 0);
    TF_CHECK(strstr(buf, "\"params\"") != NULL);
    TF_CHECK(strstr(buf, "\"temperature\":26") != NULL);
    TF_CHECK(strstr(buf, "\"humidity\":62") != NULL);
    TF_CHECK(strstr(buf, "\"relay\":1") != NULL);

    tf_end();

    free_all();
}
