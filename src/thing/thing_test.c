/*
 * thing_test.c - 物模型定义 + 二进制寄存器编解码单元测试
 */

#include "test.h"
#include "thing.h"
#include "modbus_decode.h"

#include "struct_flatten.h"

#include <math.h>
#include <string.h>

static const char S_MODEL[] =
    "{"
    "\"name\":\"演示电表\",\"protocol\":\"modbus\","
    "\"properties\":["
    "{\"key\":\"temperature\",\"name\":\"温度\",\"unit\":\"C\",\"type\":\"float\","
    "\"mode\":\"r\",\"register_type\":\"holding_register\",\"address\":\"0\","
    "\"format\":\"int16\",\"rate\":0.1,\"min\":-40,\"max\":85},"
    "{\"key\":\"relay\",\"type\":\"bool\",\"mode\":\"rw\","
    "\"register_type\":\"coil\",\"address\":\"H12\",\"format\":\"uint16\",\"bit\":1},"
    "{\"key\":\"voltage\",\"type\":\"float\",\"mode\":\"r\","
    "\"register_type\":\"input_register\",\"address\":\"0x1F\","
    "\"format\":\"float32\",\"little_endian\":1}"
    "],"
    "\"events\":["
    "{\"name\":\"alarm\",\"type\":\"alert\",\"params\":["
    "{\"key\":\"value\",\"name\":\"值\",\"unit\":\"C\",\"type\":\"float\",\"precision\":1}"
    "]},"
    "{\"name\":\"fault\",\"type\":\"fault\"}"
    "],"
    "\"services\":["
    "{\"name\":\"reboot\",\"params\":[{\"key\":\"delay\",\"type\":\"int\"}],"
    "\"returns\":[{\"key\":\"ok\",\"type\":\"bool\"}]}"
    "]"
    "}";

static bool load_model(const char *json, thing_model_t *def)
{
    return thing_model_from_json_text(def, "m-test", json) == 0;
}

static void prop_init(thing_property_t *p, uint8_t reg, uint16_t addr,
                      uint8_t fmt, bool le)
{
    thing_property_t_defaults(p);
    p->register_type = reg;
    p->address = addr;
    p->format = fmt;
    p->little_endian = le;
}

/* 编码后再解码，返回解码结果 */
static int enc_dec(const thing_property_t *p, float value, float *out)
{
    uint16_t regs[4] = { 0U, 0U, 0U, 0U };
    uint8_t bits[2] = { 0U, 0U };

    if (modbus_property_encode(p, 0U, value, regs, 4U, bits, 16U) != 0) {
        return -1;
    }
    return modbus_property_decode(p, 0U, regs, 4U, bits, 16U, out);
}

static void test_model(void)
{
    thing_model_t def;
    const thing_property_t *p;
    const thing_event_t *ev;
    const thing_service_t *sv;

    tf_begin("thing/model");
    memset(&def, 0, sizeof(def));
    TF_CHECK(load_model(S_MODEL, &def));
    TF_CHECK_STR(def.id, "m-test");
    TF_CHECK_STR(def.protocol, "modbus");
    TF_CHECK_INT(vec_size(&def.properties), 3);       /* 空 key 被跳过 */

    p = (const thing_property_t *)vec_at(&def.properties, 0U);
    TF_CHECK_STR(p->key, "temperature");
    TF_CHECK_INT(p->register_type, THING_REG_HOLDING);
    TF_CHECK_INT(p->address, 0);
    TF_CHECK_INT(p->format, THING_FMT_I16);
    TF_CHECK(p->min < p->max);
    TF_CHECK_NEAR(p->rate, 0.1, 0.0001);

    p = (const thing_property_t *)vec_at(&def.properties, 1U);
    TF_CHECK_STR(p->key, "relay");
    TF_CHECK_INT(p->register_type, THING_REG_COIL);
    TF_CHECK_INT(p->address, 12);                   /* "H12" 前缀被剥离 */
    TF_CHECK_INT(p->bit, 1);

    p = (const thing_property_t *)vec_at(&def.properties, 2U);
    TF_CHECK_STR(p->key, "voltage");
    TF_CHECK_INT(p->register_type, THING_REG_INPUT);
    TF_CHECK_INT(p->address, 0x1FU);
    TF_CHECK_INT(p->format, THING_FMT_F32);
    TF_CHECK(p->little_endian);

    TF_CHECK_INT(vec_size(&def.events), 2);
    ev = (const thing_event_t *)vec_at(&def.events, 0U);
    TF_CHECK_STR(ev->name, "alarm");
    TF_CHECK_INT(ev->type, THING_EVENT_ALERT);
    TF_CHECK_INT(vec_size(&ev->params), 1);
    {
        const thing_param_t *pa = (const thing_param_t *)vec_at(&ev->params, 0U);

        TF_CHECK_STR(pa->key, "value");
        TF_CHECK_STR(pa->unit, "C");
        TF_CHECK_INT(pa->type, THING_DT_FLOAT);
        TF_CHECK_INT(pa->precision, 1);
    }
    ev = (const thing_event_t *)vec_at(&def.events, 1U);
    TF_CHECK_INT(ev->type, THING_EVENT_FAULT);
    TF_CHECK_INT(vec_size(&ev->params), 0);

    TF_CHECK_INT(vec_size(&def.services), 1);    /* 空 name 被跳过 */
    sv = (const thing_service_t *)vec_at(&def.services, 0U);
    TF_CHECK_STR(sv->name, "reboot");
    TF_CHECK_INT(vec_size(&sv->params), 1);
    TF_CHECK_INT(vec_size(&sv->returns), 1);

    STRUCT_FREE(thing_model_t, &def);
    tf_end();
}

static void test_decode(void)
{
    thing_property_t p;
    uint16_t regs[4];
    uint8_t bits[2];
    float v = 0.0f;

    tf_begin("thing/decode");

    /* u16 / i16 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U16, false);
    regs[0] = 0x1234U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0x1234);
    p.little_endian = true;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0x3412);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I16, false);
    regs[0] = 0xFFFEU;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, -2);

    /* u8 / i8：取低字节 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U8, false);
    regs[0] = 0x12ABU;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0xAB);
    p.little_endian = true;
    regs[0] = 0xAB12U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0xAB);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I8, false);
    regs[0] = 0x0080U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, -128);

    /* BCD：合法 / 非法 nibble */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_BCD, false);
    regs[0] = 0x1234U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 1234);
    regs[0] = 0x1A34U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), -2);

    /* u32 / i32 / f32：字序 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U32, true);
    regs[0] = 0x0002U;
    regs[1] = 0x0001U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 2U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 65538);
    p.little_endian = false;
    regs[0] = 0x0001U;
    regs[1] = 0x0002U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 2U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 65538);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I32, false);
    regs[0] = 0xFFFFU;
    regs[1] = 0xFFFEU;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 2U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, -2);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_F32, true);
    regs[0] = 0x8000U;                 /* 220.5f = 0x435C8000，le 低字在前 */
    regs[1] = 0x435CU;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 2U, NULL, 0U, &v), 0);
    TF_CHECK_NEAR(v, 220.5, 0.001);

    /* f64：le / 非 le（修正旧实现字序颠倒） */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_F64, true);
    regs[0] = 0x0000U;
    regs[1] = 0x0000U;
    regs[2] = 0x0000U;
    regs[3] = 0x3FF8U;                 /* 1.5 = 0x3FF8000000000000 */
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK_NEAR(v, 1.5, 0.000001);
    p.little_endian = false;
    regs[0] = 0x3FF8U;
    regs[1] = 0x0000U;
    regs[2] = 0x0000U;
    regs[3] = 0x0000U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK_NEAR(v, 1.5, 0.000001);

    /* bit 位（1 基） */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U16, false);
    p.bit = 3U;
    regs[0] = 0x0004U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 1);
    regs[0] = 0x0000U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0);

    /* 线圈 / 离散输入 */
    prop_init(&p, THING_REG_COIL, 5U, THING_FMT_U16, false);
    memset(bits, 0, sizeof(bits));
    bits[0] = 0x20U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, NULL, 0U, bits, 8U, &v), 0);
    TF_CHECK_INT((int)v, 1);

    /* 越界 */
    prop_init(&p, THING_REG_HOLDING, 2U, THING_FMT_U16, false);
    regs[0] = 1U;
    TF_CHECK_INT(modbus_property_decode(&p, 0U, regs, 1U, NULL, 0U, &v), -1);
    TF_CHECK_INT(modbus_property_decode(&p, 3U, regs, 1U, NULL, 0U, &v), -1);

    tf_end();
}

static void test_encode(void)
{
    thing_property_t p;
    float v = 0.0f;
    uint16_t regs[4];
    uint8_t bits[2];

    tf_begin("thing/encode");

    /* 各格式 roundtrip */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U16, false);
    TF_CHECK_INT(enc_dec(&p, 4660.0f, &v), 0);
    TF_CHECK_INT((int)v, 4660);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I16, false);
    TF_CHECK_INT(enc_dec(&p, -2.0f, &v), 0);
    TF_CHECK_INT((int)v, -2);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U8, true);
    TF_CHECK_INT(enc_dec(&p, 171.0f, &v), 0);
    TF_CHECK_INT((int)v, 171);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I8, true);
    TF_CHECK_INT(enc_dec(&p, -128.0f, &v), 0);
    TF_CHECK_INT((int)v, -128);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_BCD, false);
    TF_CHECK_INT(enc_dec(&p, 1234.0f, &v), 0);
    TF_CHECK_INT((int)v, 1234);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U32, true);
    TF_CHECK_INT(enc_dec(&p, 65538.0f, &v), 0);
    TF_CHECK_INT((int)v, 65538);
    p.little_endian = false;
    TF_CHECK_INT(enc_dec(&p, 65538.0f, &v), 0);
    TF_CHECK_INT((int)v, 65538);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I32, false);
    TF_CHECK_INT(enc_dec(&p, -2.0f, &v), 0);
    TF_CHECK_INT((int)v, -2);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_F32, true);
    TF_CHECK_INT(enc_dec(&p, 220.5f, &v), 0);
    TF_CHECK_NEAR(v, 220.5, 0.001);
    p.little_endian = false;
    TF_CHECK_INT(enc_dec(&p, 220.5f, &v), 0);
    TF_CHECK_NEAR(v, 220.5, 0.001);

    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_F64, true);
    TF_CHECK_INT(enc_dec(&p, 1.5f, &v), 0);
    TF_CHECK_NEAR(v, 1.5, 0.000001);
    p.little_endian = false;
    TF_CHECK_INT(enc_dec(&p, 1.5f, &v), 0);
    TF_CHECK_NEAR(v, 1.5, 0.000001);

    /* rate / correct 逆变换 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I16, false);
    p.rate = 0.1f;
    p.correct = 5.0f;
    TF_CHECK_INT(enc_dec(&p, 25.5f, &v), 0);
    TF_CHECK_NEAR(v, 25.5, 0.01);

    /* 越界 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U8, false);
    TF_CHECK_INT(enc_dec(&p, 256.0f, &v), -1);
    TF_CHECK_INT(enc_dec(&p, -1.0f, &v), -1);
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I8, false);
    TF_CHECK_INT(enc_dec(&p, 128.0f, &v), -1);
    TF_CHECK_INT(enc_dec(&p, -129.0f, &v), -1);
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U16, false);
    TF_CHECK_INT(enc_dec(&p, 65536.0f, &v), -1);
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_I16, false);
    TF_CHECK_INT(enc_dec(&p, -32769.0f, &v), -1);
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_BCD, false);
    TF_CHECK_INT(enc_dec(&p, 10000.0f, &v), -1);

    /* NaN / Inf */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_F32, false);
    TF_CHECK_INT(enc_dec(&p, NAN, &v), -1);
    TF_CHECK_INT(enc_dec(&p, INFINITY, &v), -1);

    /* bit 位：读改写保留其它位 */
    prop_init(&p, THING_REG_HOLDING, 0U, THING_FMT_U16, false);
    p.bit = 2U;
    regs[0] = 0x0005U;
    TF_CHECK_INT(modbus_property_encode(&p, 0U, 1.0f, regs, 1U, NULL, 0U), 0);
    TF_CHECK_INT(regs[0], 0x0007);
    TF_CHECK_INT(modbus_property_encode(&p, 0U, 0.0f, regs, 1U, NULL, 0U), 0);
    TF_CHECK_INT(regs[0], 0x0005);

    /* 线圈：保留其它位 */
    prop_init(&p, THING_REG_COIL, 1U, THING_FMT_U16, false);
    bits[0] = 0x01U;
    TF_CHECK_INT(modbus_property_encode(&p, 0U, 1.0f, NULL, 0U, bits, 8U), 0);
    TF_CHECK_INT(bits[0], 0x03);
    TF_CHECK_INT(modbus_property_encode(&p, 0U, 0.0f, NULL, 0U, bits, 8U), 0);
    TF_CHECK_INT(bits[0], 0x01);

    /* 越界 */
    prop_init(&p, THING_REG_HOLDING, 2U, THING_FMT_U16, false);
    regs[0] = 0U;
    TF_CHECK_INT(modbus_property_encode(&p, 0U, 1.0f, regs, 1U, NULL, 0U), -1);

    tf_end();
}

static void test_flatten(void)
{
    thing_model_t def;
    thing_model_t back;
    thing_model_t from_bytes;
    uint8_t flat[4096];
    uint32_t need = 0U;
    int rc;

    tf_begin("thing/flatten");

    memset(&def, 0, sizeof(def));
    TF_CHECK(load_model(S_MODEL, &def));
    TF_CHECK_INT(struct_flatten_size(thing_model_t_desc(), &def, &need),
                 ST_OK);
    TF_CHECK(need > 0U && need <= sizeof(flat));
    rc = struct_flatten(thing_model_t_desc(), &def, flat, need);
    TF_CHECK_INT(rc, (int)need);

    memset(&back, 0, sizeof(back));
    rc = struct_unflatten(thing_model_t_desc(), &back, flat, need);
    TF_CHECK_INT(rc, (int)need);
    TF_CHECK_STR(back.id, "m-test");
    TF_CHECK_INT(vec_size(&back.properties), 3);
    TF_CHECK_INT(vec_size(&back.events), 2);
    TF_CHECK_INT(vec_size(&back.services), 1);
    {
        const thing_event_t *ev = (const thing_event_t *)vec_at(&back.events, 0U);

        TF_CHECK_STR(ev->name, "alarm");
        TF_CHECK_INT(vec_size(&ev->params), 1);
    }

    STRUCT_FREE(thing_model_t, &back);

    /* thing_model_from_bytes：直接从扁平字节还原 */
    memset(&from_bytes, 0, sizeof(from_bytes));
    TF_CHECK_INT(thing_model_from_bytes(&from_bytes, "m-bytes", flat, need), 0);
    TF_CHECK_STR(from_bytes.id, "m-bytes");
    TF_CHECK_INT(vec_size(&from_bytes.properties), 3);
    TF_CHECK_INT(vec_size(&from_bytes.events), 2);
    TF_CHECK_INT(vec_size(&from_bytes.services), 1);

    /* 数据不完整 */
    TF_CHECK_INT(thing_model_from_bytes(&from_bytes, "m-bytes", flat,
                                        need - 1U), -1);

    STRUCT_FREE(thing_model_t, &from_bytes);
    STRUCT_FREE(thing_model_t, &def);
    tf_end();
}

/* ---------------- 模型注册表（只存指针，不复制） ---------------- */

static void test_registry(void)
{
    thing_model_t m1;
    thing_model_t m1b;
    thing_model_t m2;
    thing_model_t empty;

    tf_begin("thing/模型注册表");

    thing_model_reset();
    TF_CHECK_INT(thing_model_count(), 0U);

    memset(&m1, 0, sizeof(m1));
    strncpy(m1.id, "m1", sizeof(m1.id) - 1U);
    memset(&m1b, 0, sizeof(m1b));
    strncpy(m1b.id, "m1", sizeof(m1b.id) - 1U);
    memset(&m2, 0, sizeof(m2));
    strncpy(m2.id, "m2", sizeof(m2.id) - 1U);
    memset(&empty, 0, sizeof(empty));

    /* 参数校验：空指针 / 空 id */
    TF_CHECK_INT(thing_model_register(NULL), -1);
    TF_CHECK_INT(thing_model_register(&empty), -1);

    /* 注册后能按 id 查到，且是同一块内存（未复制模型） */
    TF_CHECK_INT(thing_model_register(&m1), 0);
    TF_CHECK_INT(thing_model_count(), 1U);
    TF_CHECK(thing_model_find("m1") == &m1);
    TF_CHECK(thing_model_find("nope") == NULL);
    TF_CHECK(thing_model_find(NULL) == NULL);

    /* 同 id 覆盖：条目数不变，指向新模型 */
    TF_CHECK_INT(thing_model_register(&m1b), 0);
    TF_CHECK_INT(thing_model_count(), 1U);
    TF_CHECK(thing_model_find("m1") == &m1b);

    /* 不同 id 各占一条 */
    TF_CHECK_INT(thing_model_register(&m2), 0);
    TF_CHECK_INT(thing_model_count(), 2U);
    TF_CHECK(thing_model_find("m2") == &m2);

    /* 反注册 */
    TF_CHECK_INT(thing_model_unregister(NULL), -1);
    TF_CHECK_INT(thing_model_unregister("nope"), -1);
    TF_CHECK_INT(thing_model_unregister("m1"), 0);
    TF_CHECK_INT(thing_model_count(), 1U);
    TF_CHECK(thing_model_find("m1") == NULL);

    /* 清空（只清条目，模型仍在调用方手上） */
    thing_model_reset();
    TF_CHECK_INT(thing_model_count(), 0U);
    TF_CHECK(thing_model_find("m2") == NULL);

    tf_end();
}

void ut_thing(void)
{
    test_model();
    test_decode();
    test_encode();
    test_flatten();
    test_registry();
}
