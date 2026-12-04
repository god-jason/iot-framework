/*
 * gateway_test.c - 网关单元测试（不依赖网络/硬件）
 *
 *   gw/json        主站/设备/模型解析（模型池共享、poller 合并）
 *   gw/decode      属性解码：缩放、字序、取位、BCD、越界
 *   gw/values      值表写入（map：key -> {ts,var_t value,qual,dirty}）
 *   gw/report-json 上报载荷组包（平台报文结构 + 单帧点数限制）
 */

#include "test.h"
#include "gateway.h"
#include "modbus_decode.h"

#include "ros.h"
#include "var.h"
#include "var_json.h"

#include <string.h>
#include <stdio.h>

static const char S_LINKS[] =
    "[{\"id\":\"rtu-1\",\"type\":\"serial\",\"uart\":\"uart1\","
    "\"baud\":9600}]";

static const char S_DEVICES[] =
    "["
    "{\"id\":\"dev-1\",\"product_id\":\"m1\","
    "\"link_id\":\"rtu-1\",\"address\":\"1\",\"interval\":1000},"
    "{\"id\":\"dev-2\",\"product_id\":\"m2\","
    "\"link_id\":\"rtu-1\",\"address\":\"H2\"}"
    "]";

static const char S_MODEL1[] =
    "{"
    "\"protocol\":\"modbus\","
    "\"properties\":["
    "{\"key\":\"temperature\",\"type\":\"float\",\"precision\":1,"
    "\"register_type\":\"holding_register\",\"address\":\"0\","
    "\"format\":\"int16\",\"rate\":0.1},"
    "{\"key\":\"humidity\",\"type\":\"float\",\"precision\":0,"
    "\"register_type\":\"holding_register\",\"address\":\"1\","
    "\"format\":\"uint16\",\"rate\":0.1},"
    "{\"key\":\"voltage\",\"type\":\"float\",\"precision\":3,"
    "\"register_type\":\"holding_register\",\"address\":\"2\","
    "\"format\":\"float32\",\"little_endian\":1},"
    "{\"key\":\"relay\",\"type\":\"bool\","
    "\"register_type\":\"holding_register\",\"address\":\"0\","
    "\"format\":\"uint16\",\"bit\":2}"
    "]}";

static const char S_MODEL2[] =
    "{"
    "\"properties\":["
    "{\"key\":\"a\",\"register_type\":\"input_register\",\"address\":\"10\","
    "\"format\":\"uint16\"},"
    "{\"key\":\"b\",\"register_type\":\"input_register\",\"address\":\"11\","
    "\"format\":\"uint16\",\"correct\":5},"
    "{\"key\":\"c\",\"register_type\":\"holding_register\",\"address\":\"20\","
    "\"format\":\"bcd\"}"
    "]}";

static void load_all(void)
{
    char sb[GATEWAY_JSON_MAX];
    var_t root;
    uint32_t i;
    gateway_config_t cfg;

    memset(&cfg, 0, sizeof(cfg));
    cfg.dir = "/gw";
    (void)gateway_init(&cfg);
    gateway_set_report_period(30000U);
    gateway_set_report_max_points(2U);

    /* 1) 主站/连接 */
    var_init(&root);
    TF_CHECK(var_from_json_ex(S_LINKS, &root, sb, sizeof(sb)));
    TF_CHECK(root.type == VAR_ARRAY);
    for (i = 0U; i < var_array_size(&root); i++) {
        TF_CHECK(gateway_master_add(var_array_get(&root, i)) != NULL);
    }
    var_free(&root);

    /* 2) 设备表 */
    var_init(&root);
    TF_CHECK(var_from_json_ex(S_DEVICES, &root, sb, sizeof(sb)));
    TF_CHECK(root.type == VAR_ARRAY);
    for (i = 0U; i < var_array_size(&root); i++) {
        const var_t *it = var_array_get(&root, i);
        const var_t *lv = var_object_get(it, "link_id");
        const char *link_id =
            (lv != NULL && lv->type == VAR_STRING) ? lv->value.s : NULL;
        gateway_master_t *m =
            (link_id != NULL) ? gateway_master_find(link_id) : NULL;

        if (m == NULL) {
            m = gateway_master_at(0U);
        }
        TF_CHECK(m != NULL);
        TF_CHECK(gateway_dev_add(m, it) != NULL);
    }
    var_free(&root);

    /* 3) 物模型 + 绑定 */
    var_init(&root);
    TF_CHECK(var_from_json_ex(S_MODEL1, &root, sb, sizeof(sb)));
    TF_CHECK(gateway_model_from_var("m1", &root) != NULL);
    var_free(&root);

    var_init(&root);
    TF_CHECK(var_from_json_ex(S_MODEL2, &root, sb, sizeof(sb)));
    TF_CHECK(gateway_model_from_var("m2", &root) != NULL);
    var_free(&root);

    TF_CHECK_INT(gateway_dev_bind(gateway_dev_find("dev-1"),
                                  gateway_model_find("m1")), GATEWAY_OK);
    TF_CHECK_INT(gateway_dev_bind(gateway_dev_find("dev-2"),
                                  gateway_model_find("m2")), GATEWAY_OK);
}

void ut_gateway(void)
{
    gateway_master_t *m;
    gateway_dev_t *d1;
    gateway_dev_t *d2;
    const gateway_model_t *m1;
    const gateway_model_t *m2;
    const thing_property_t *pr;
    gateway_poller_t poller;
    uint16_t regs[4];
    float v = 0.0f;
    char buf[256];
    int n;

    /* ------------------------------ 解析 ------------------------------ */
    tf_begin("gateway/json");

    load_all();
    TF_CHECK_INT(gateway_master_count(), 1);
    m = gateway_master_at(0U);
    TF_CHECK(m != NULL);
    TF_CHECK_INT(m->link.base.kind, GATEWAY_LINK_RTU);
    TF_CHECK_INT(vec_size(&m->devs), 2);
    TF_CHECK_INT(gateway_model_count(), 2);
    TF_CHECK_INT(gateway_report_period_ms(), 30000);
    TF_CHECK_INT(gateway_report_max_points(), 2);

    d1 = gateway_find_dev("dev-1");
    TF_CHECK(d1 != NULL);
    TF_CHECK_INT(d1->base.address, 1);
    TF_CHECK_INT(d1->base.interval, 1000);
    TF_CHECK_STR(d1->base.product_id, "m1");
    TF_CHECK(d1->master == m);

    m1 = d1->model;
    TF_CHECK(m1 != NULL);
    TF_CHECK_INT(vec_size(&m1->def.properties), 4);
    TF_CHECK_INT(vec_size(&m1->pollers), 1);      /* 自动生成：0..3 合并为一个 */
    TF_CHECK_INT(m1->def.refs, 1);

    d2 = gateway_find_dev("dev-2");
    TF_CHECK(d2 != NULL);
    TF_CHECK_INT(d2->base.address, 2);            /* "H2" 前缀被剥离 */
    m2 = d2->model;
    TF_CHECK(m2 != NULL);
    TF_CHECK_INT(vec_size(&m2->pollers), 2);      /* 10,11 合并 + 20 独立 */
    {
        const gateway_poller_t *p0 = (const gateway_poller_t *)vec_at(&m2->pollers, 0U);
        const gateway_poller_t *p1 = (const gateway_poller_t *)vec_at(&m2->pollers, 1U);

        TF_CHECK_INT(p0->addr, 10);
        TF_CHECK_INT(p0->len, 2);
        TF_CHECK_INT(p1->addr, 20);
    }

    /* ------------------------------ 解码 ------------------------------ */
    tf_begin("gateway/decode");

    poller.reg = THING_REG_HOLDING;
    poller.addr = 0U;
    poller.len = 4U;

    regs[0] = 255U;
    regs[1] = 623U;
    {
        float f = 220.5f;
        uint32_t u;

        memcpy(&u, &f, sizeof(u));
        regs[2] = (uint16_t)(u & 0xFFFFU);
        regs[3] = (uint16_t)(u >> 16);
    }

    pr = (const thing_property_t *)vec_at(&m1->def.properties, 0U);
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK((v > 25.4f) && (v < 25.6f));

    pr = (const thing_property_t *)vec_at(&m1->def.properties, 1U);
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK((v > 62.2f) && (v < 62.4f));

    pr = (const thing_property_t *)vec_at(&m1->def.properties, 2U);
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK((v > 220.4f) && (v < 220.6f));

    pr = (const thing_property_t *)vec_at(&m1->def.properties, 3U);   /* bit2 */
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 1);
    regs[0] = 0x0001U;
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 4U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 0);

    pr = (const thing_property_t *)vec_at(&m2->def.properties, 2U);   /* BCD */
    poller.reg = THING_REG_HOLDING;
    poller.addr = 20U;
    poller.len = 1U;
    regs[0] = 0x1234U;
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 1U, NULL, 0U, &v), 0);
    TF_CHECK_INT((int)v, 1234);

    poller.addr = 21U;
    TF_CHECK_INT(modbus_property_decode(pr, poller.addr, regs, 1U, NULL, 0U, &v), -1);

    /* ------------------------------ 值表 ------------------------------ */
    tf_begin("gateway/values");

    {
        gateway_value_t *val;

        TF_CHECK_INT(d1->value_count, 4);     /* 绑定模型时预建 */
        val = gateway_dev_value(d1, "temperature");
        TF_CHECK(val != NULL);
        TF_CHECK_INT(val->qual, GATEWAY_Q_NOT_INIT);

        pr = (const thing_property_t *)vec_at(&m1->def.properties, 0U);
        gateway_dev_value_update(d1, pr, 25.5f, 1234U);
        val = gateway_dev_value(d1, "temperature");
        TF_CHECK_INT(val->qual, GATEWAY_Q_GOOD);
        TF_CHECK_INT(val->ts, 1234);
        TF_CHECK(val->dirty);
        TF_CHECK_INT(val->value.type, VAR_FLOAT32);   /* precision=1 */

        pr = (const thing_property_t *)vec_at(&m1->def.properties, 1U);
        gateway_dev_value_update(d1, pr, 62.4f, 1235U);
        val = gateway_dev_value(d1, "humidity");
        TF_CHECK_INT(val->value.type, VAR_INT32);
        TF_CHECK_INT(val->value.value.i32, 62);

        val->dirty = false;
        gateway_dev_value_update(d1, pr, 62.4f, 1236U);    /* 同值不重报 */
        TF_CHECK(!val->dirty);

        gateway_dev_value_set_bad(d1, pr);
        TF_CHECK_INT(val->qual, GATEWAY_Q_BAD);
        gateway_dev_value_update(d1, pr, 62.4f, 1237U);
        TF_CHECK_INT(val->qual, GATEWAY_Q_GOOD);
        TF_CHECK(val->dirty);
    }

    /* ------------------------------ 上报组包 ------------------------------ */
    tf_begin("gateway/report-json");

    {
        map_iter_t it;
        map_item_t item;

        map_iter_begin(&d1->values, &it);
        while (map_iter_next(&it, &item)) {
            gateway_value_t *val = (gateway_value_t *)item.value;

            val->qual = GATEWAY_Q_GOOD;
            val->dirty = true;
        }
        gateway_dev_value_update(d1, (const thing_property_t *)vec_at(&m1->def.properties, 0U),
                            25.5f, 1U);
        gateway_dev_value_update(d1, (const thing_property_t *)vec_at(&m1->def.properties, 1U),
                            62.0f, 1U);
        gateway_dev_value_update(d1, (const thing_property_t *)vec_at(&m1->def.properties, 2U),
                            220.5f, 1U);
        gateway_dev_value_update(d1, (const thing_property_t *)vec_at(&m1->def.properties, 3U),
                            1.0f, 1U);

        gateway_set_report_max_points(4U);
        n = gateway_uplink_build_json(d1, true, buf, sizeof(buf));
        TF_CHECK(n > 0);
        TF_CHECK(strstr(buf, "\"params\"") != NULL);
        TF_CHECK(strstr(buf, "\"temperature\":25.5") != NULL);
        TF_CHECK(strstr(buf, "\"humidity\":62") != NULL);
        TF_CHECK(strstr(buf, "\"relay\":1") != NULL);
        TF_CHECK(strstr(buf, "\"voltage\":220.5") != NULL);
        TF_CHECK(strstr(buf, "\"time\"") != NULL);

        gateway_set_report_max_points(2U);      /* 单帧最多 2 个点 */
        n = gateway_uplink_build_json(d1, true, buf, sizeof(buf));
        TF_CHECK(n > 0);
        TF_CHECK(strstr(buf, "\"voltage\"") == NULL);

        map_iter_begin(&d1->values, &it);
        while (map_iter_next(&it, &item)) {
            ((gateway_value_t *)item.value)->dirty = false;
        }
        TF_CHECK_INT(gateway_uplink_build_json(d1, false, buf, sizeof(buf)), 0);
    }

    /* ------------------------------ 模型 IO ------------------------------ */
    tf_begin("gateway/model-io");

    {
        gateway_model_t *mio;
        gateway_model_t *mback;
        uint8_t flat[1024];
        uint32_t need = 0U;
        const thing_property_t *p;
        int rc;

        /* JSON 文本（旧 schema） */
        mio = gateway_model_from_json_text("m-io", S_MODEL1);
        TF_CHECK(mio != NULL);
        TF_CHECK_STR(mio->def.protocol, "modbus");
        TF_CHECK_INT(vec_size(&mio->def.properties), 4);
        TF_CHECK_INT(vec_size(&mio->pollers), 1);

        /* 扁平化编码 */
        TF_CHECK_INT(gateway_model_flatten_size(mio, &need), ST_OK);
        TF_CHECK(need > 0U && need <= sizeof(flat));
        rc = gateway_model_flatten(mio, flat, need);
        TF_CHECK_INT(rc, (int)need);

        /* 从扁平数据还原（新 id） */
        mback = gateway_model_from_flatten("m-io-2", flat, need);
        TF_CHECK(mback != NULL);
        TF_CHECK_STR(mback->def.id, "m-io-2");
        TF_CHECK_INT(vec_size(&mback->def.properties), 4);
        TF_CHECK_INT(vec_size(&mback->pollers), 1);
        p = (const thing_property_t *)vec_at(&mback->def.properties, 0U);
        TF_CHECK_STR(p->key, "temperature");
        TF_CHECK_INT(p->register_type, THING_REG_HOLDING);
        TF_CHECK_INT(p->address, 0);
        TF_CHECK_INT(p->format, THING_FMT_I16);
        TF_CHECK((p->rate > 0.09f) && (p->rate < 0.11f));
        p = (const thing_property_t *)vec_at(&mback->def.properties, 2U);
        TF_CHECK_INT(p->format, THING_FMT_F32);
        TF_CHECK(p->little_endian);
        {
            const gateway_poller_t *pl =
                (const gateway_poller_t *)vec_at(&mback->pollers, 0U);

            TF_CHECK_INT(pl->addr, 0);
            TF_CHECK_INT(pl->len, 4);
        }

        /* 同 id 复用原对象，避免已绑定设备持有失效指针 */
        TF_CHECK(gateway_model_from_flatten("m-io-2", flat, need) == mback);

        gateway_model_release(mback);
        gateway_model_release(mio);
    }

    tf_end();
}

/* ============================== 并发与锁 ============================== */

static volatile uint32_t s_stop;
static volatile uint32_t s_poll_runs;
static volatile uint32_t s_load_runs;
static ros_task_t s_poll_task;
static ros_task_t s_load_task;
static uint8_t s_poll_stack[3072];
static uint8_t s_load_stack[3072];

/* 采集线程：不停轮询（模拟网关主线程） */
static void conc_poll_entry(void *arg)
{
    (void)arg;
    while (s_stop == 0U) {
        (void)gateway_poll_once(NULL);
        s_poll_runs++;
        ros_yield();
    }
    ros_task_exit();
}

/* 命令线程：不停重载配置（释放并重建主站/设备/物模型） */
static void conc_load_entry(void *arg)
{
    char sb[GATEWAY_JSON_MAX];
    var_t root;
    uint32_t i;

    (void)arg;
    while (s_stop == 0U) {
        gateway_master_reset();
        gateway_model_reset();

        var_init(&root);
        if (var_from_json_ex(S_LINKS, &root, sb, sizeof(sb))) {
            for (i = 0U; i < var_array_size(&root); i++) {
                (void)gateway_master_add(var_array_get(&root, i));
            }
            var_free(&root);
        }

        var_init(&root);
        if (var_from_json_ex(S_DEVICES, &root, sb, sizeof(sb))) {
            for (i = 0U; i < var_array_size(&root); i++) {
                const var_t *it = var_array_get(&root, i);
                gateway_master_t *m = gateway_master_at(0U);

                if (m != NULL) {
                    (void)gateway_dev_add(m, it);
                }
            }
            var_free(&root);
        }

        var_init(&root);
        if (var_from_json_ex(S_MODEL1, &root, sb, sizeof(sb))) {
            (void)gateway_model_from_var("m1", &root);
            var_free(&root);
            (void)gateway_dev_bind(gateway_dev_find("dev-1"),
                                   gateway_model_find("m1"));
        }

        s_load_runs++;
        ros_yield();
    }
    ros_task_exit();
}
