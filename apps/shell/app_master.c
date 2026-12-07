/*
 * app_master.c - PC shell 接入 IoT-DMP 平台
 *
 * 演示流程：
 *   1. net_init()：初始化 PC socket；
 *   2. master_init()：HMAC-MD5 鉴权参数与 7 个下行主题订阅；
 *   3. 上报 status/report 与 property/report；
 *   4. 在指定时长内 master_tick() 轮询下行，按主题回调打印并回复。
 */

#include "app_master.h"

#include "app_config.h"
#include "master.h"
#include "net.h"
#include "ros.h"
#include "command.h"
#include "var_json.h"

#include <stdio.h>

#define DEMO_MASTER_HOST        "47.114.32.128"
#define DEMO_MASTER_PORT        1883U
#define DEMO_MASTER_DEVICE_ID   "abe3b1849d344789924e75adb249"
#define DEMO_MASTER_MODEL_ID    "36e65ed9b72b4610acaa45b2561a"
#define DEMO_MASTER_SECRET      "123456"
#define DEMO_MASTER_SECONDS     60U

/* --------------------------------------------------------- var 参数组装 */

/* 示例属性：{"temperature":25.5,"humidity":62.5,"light":0} */
static void make_property(var_t *out)
{
    if (var_object_new(out) == NULL) {
        return;
    }
    (void)var_object_put_float32(out, "temperature", 25.5f);
    (void)var_object_put_float32(out, "humidity", 62.5f);
    (void)var_object_put_int32(out, "light", 0);
}

/* 状态参数：{"firmware":"v1.0.0","version":"1.0.0","uptime":N} */
static void make_status(var_t *out, uint32_t uptime_s)
{
    if (var_object_new(out) == NULL) {
        return;
    }
    (void)var_object_put_str(out, "firmware", "v1.0.0");
    (void)var_object_put_str(out, "version", "1.0.0");
    (void)var_object_put_int32(out, "uptime", (int32_t)uptime_s);
}

/* --------------------------------------------------------------- 下行回调 */

static void print_msg(const char *tag, const master_msg_t *msg)
{
    ros_printf("master <- [%s] %s\n", tag,
               (msg->topic != NULL) ? msg->topic : "?");
    if (msg->id != NULL && msg->id[0] != '\0') {
        ros_printf("  id      : %s\n", msg->id);
    }
    if (msg->service != NULL) {
        ros_printf("  service : %s\n", msg->service);
    }
    if (msg->params != NULL) {
        char *text = var_to_json(msg->params);

        if (text != NULL) {
            ros_printf("  params  : %s\n", text);
            var_free_json(text);
        }
    }
}

static void reply_simple(const char *tag, const master_msg_t *msg)
{
    print_msg(tag, msg);
    (void)master_reply(msg, 1, "success", NULL);
}

static void on_property_set(const master_msg_t *msg, void *user)
{
    (void)user;
    reply_simple("property/set", msg);
}

static void on_property_get(const master_msg_t *msg, void *user)
{
    var_t data;

    (void)user;
    print_msg("property/get", msg);
    make_property(&data);
    (void)master_reply(msg, 1, "success", &data);
    var_free(&data);
}

static void on_service_call(const master_msg_t *msg, void *user)
{
    var_t data;

    (void)user;
    print_msg("service/call", msg);
    if (var_object_new(&data) != NULL) {
        (void)var_object_put_bool(&data, "executed", true);
        (void)master_reply(msg, 1, "success", &data);
        var_free(&data);
    } else {
        (void)master_reply(msg, 1, "success", NULL);
    }
}

static void on_setting_set(const master_msg_t *msg, void *user)
{
    (void)user;
    reply_simple("setting/set", msg);
}

static void on_setting_get(const master_msg_t *msg, void *user)
{
    (void)user;
    reply_simple("setting/get", msg);
}

static void on_database_sync(const master_msg_t *msg, void *user)
{
    (void)user;
    reply_simple("database/sync", msg);
}

static void on_database_load(const master_msg_t *msg, void *user)
{
    (void)user;
    reply_simple("database/load", msg);
}

static void on_other(const master_msg_t *msg, void *user)
{
    (void)user;
    print_msg("other", msg);
}

/* ------------------------------------------------------- 应用启动入口 */

int app_master_start(void)
{
    const master_cfg_t *cc = app_config_master();
    master_config_t cfg;

    if (cc == NULL) {
        return -1;
    }
    if (net_init() != NET_OK) {
        return -1;
    }

    cfg.host = cc->host;
    cfg.port = (cc->port != 0U) ? cc->port : 1883U;
    cfg.device_id = cc->device_id;
    cfg.model_id = cc->model_id;
    cfg.model_secret = cc->model_secret;
    cfg.keepalive_s = cc->keepalive_s;
    cfg.clean_session = cc->clean_session;

    /* 不注册演示回调：下行由 gateway_uplink_attach 的 fallback 处理 */
    if (master_init(&cfg, NULL) != 0) {
        return -1;
    }
    return (master_start() == NET_OK) ? 0 : -1;
}

int app_master_tick(uint32_t timeout_ms)
{
    return master_tick(timeout_ms);
}

/* --------------------------------------------------------------- 命令实现 */

static int cmd_master(cmd_ctx_t *ctx, const char *args)
{
    char abuf[96];
    char *argv[4];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 4);
    master_config_t cfg;
    master_callbacks_t cbs = {
        .property_set = on_property_set,
        .property_get = on_property_get,
        .service_call = on_service_call,
        .setting_set = on_setting_set,
        .setting_get = on_setting_get,
        .database_sync = on_database_sync,
        .database_load = on_database_load,
        .unknown = on_other
    };
    const char *host = (argc >= 1) ? argv[0] : NULL;
    uint32_t port = 0U;
    uint32_t seconds = 0U;
    uint32_t i;
    uint32_t loops;
    var_t props;
    var_t status;
    int rc;

    (void)cmd_arg_uint((argc >= 2) ? argv[1] : NULL, &port);
    (void)cmd_arg_uint((argc >= 3) ? argv[2] : NULL, &seconds);

    if (net_init() != NET_OK) {
        cmd_printf(ctx, "master: net init failed\n");
        return -1;
    }

    cfg.host = (host != NULL && host[0] != '\0') ? host : DEMO_MASTER_HOST;
    cfg.port = (port != 0U) ? (uint16_t)port : (uint16_t)DEMO_MASTER_PORT;
    cfg.device_id = DEMO_MASTER_DEVICE_ID;
    cfg.model_id = DEMO_MASTER_MODEL_ID;
    cfg.model_secret = DEMO_MASTER_SECRET;
    cfg.keepalive_s = 60U;
    cfg.clean_session = true;

    if (master_init(&cfg, &cbs) != 0) {
        cmd_printf(ctx, "master: init failed\n");
        return -1;
    }

    cmd_printf(ctx, "master: connect %s:%u id=%s\n", cfg.host, (unsigned)cfg.port,
               cfg.device_id);
    rc = master_start();
    if (rc != NET_OK) {
        cmd_printf(ctx, "master: connect/subscribe failed (%d)\n", rc);
        cmd_printf(ctx, "master: check model_id/model_secret (CONNACK=5 = auth fail)\n");
        return -1;
    }
    cmd_printf(ctx, "master: connected, 7 topics subscribed\n");

    make_status(&status, ros_tick_get() / 1000U);
    make_property(&props);
    cmd_printf(ctx, "master: status/report -> %d\n",
               master_report_status(&status));
    cmd_printf(ctx, "master: property/report -> %d\n",
               master_report_property(&props));
    var_free(&status);
    var_free(&props);

    loops = ((seconds != 0U) ? seconds : DEMO_MASTER_SECONDS) * 5U;
    cmd_printf(ctx, "master: polling %lu s\n", (unsigned long)(loops / 5U));
    for (i = 0U; i < loops; i++) {
        rc = master_tick(200U);
        if (rc == NET_ERR_CLOSED && (i % 5U) == 0U) {
            cmd_printf(ctx, "master: offline, retrying...\n");
        }
        ros_sleep_ms(50U);
    }

    master_stop();
    cmd_printf(ctx, "master: done\n");
    return 0;
}

static const cmd_t s_master_def = {
    "master", "connect IoT-DMP platform and poll downlinks",
    cmd_master, NULL, NULL, NULL, NULL
};

void app_master_register(void)
{
    (void)cmd_register(&s_master_def);
}
