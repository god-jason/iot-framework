/*
 * app_gateway.c - PC Shell 的采集网关服务
 *
 * 流程：
 *   app_gateway_init()
 *     -> gateway_init(dir) + gateway_load() + gateway_start()
 *          读取 <dir>/links.json、devices.json、{product_id}.json
 *          建立连接、周期轮询采集、按配置上报
 *
 * 注意：Modbus 库已改为 RTU-only，原本机 Modbus TCP 模拟设备已移除；
 *       links.json 中的链路需配置为 RTU。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "gateway_config.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_thing.h"
#include "log.h"
#include "ros.h"
#include "command.h"
#include "strings.h"
#include "var.h"
#include "var_json.h"
#include "var_json_file.h"

#include <stdio.h>
#include <string.h>

/* ============================== Loader 实现 ============================== */

/* app_gateway.c 专属的 loader user：只是透传 JSON 路径前缀 */
typedef struct {
    const char *dir;
    char        sb[GATEWAY_JSON_MAX];
} gw_load_ctx_t;

/* links_loader：读 <dir>/links.json */
static int gw_links_loader(void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    uint32_t i;

    (void)var_init(&root);
    if (ctx == NULL || ctx->dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    (void)str_printf(path, sizeof(path), "%s/links.json", ctx->dir);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        return GATEWAY_ERR_JSON;
    }
    for (i = 0U; i < var_array_size(&root); i++) {
        if (gateway_master_add(var_array_get(&root, i)) == NULL) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
    }
    var_free(&root);
    return GATEWAY_OK;
}

/* devices_loader：读 <dir>/devices.json，link_id 指向已加载的主站 */
static int gw_devices_loader(void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    uint32_t i;

    (void)var_init(&root);
    if (ctx == NULL || ctx->dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    (void)str_printf(path, sizeof(path), "%s/devices.json", ctx->dir);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        return GATEWAY_ERR_JSON;
    }
    for (i = 0U; i < var_array_size(&root); i++) {
        const var_t *it = var_array_get(&root, i);
        const var_t *lv = var_object_get(it, "link_id");
        const char *link_id =
            (lv != NULL && lv->type == VAR_STRING) ? lv->value.s : NULL;
        gateway_master_t *m =
            (link_id != NULL) ? gateway_master_find(link_id) : NULL;

        if (m == NULL) {
            m = gateway_master_at(0U);      /* 未指定链路：挂第一个主站 */
        }
        if (m == NULL || gateway_dev_add(m, it) == NULL) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
    }
    var_free(&root);
    return GATEWAY_OK;
}

/* model_loader：读 <dir>/{product_id}.json；同 product_id 已加载时复用 */
static gateway_model_t *gw_model_loader(const char *product_id, void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    gateway_model_t *m;

    if (product_id == NULL || ctx == NULL || ctx->dir == NULL) {
        return NULL;
    }
    m = gateway_model_find(product_id);
    if (m != NULL) {
        return m;
    }
    (void)var_init(&root);
    (void)str_printf(path, sizeof(path), "%s/%s.json", ctx->dir, product_id);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return NULL;
    }
    m = gateway_model_from_var(product_id, &root);
    var_free(&root);
    return m;
}

/* ============================== 网关服务 ============================== */

static uint8_t s_gw_running;
static char s_gw_dir[64] = APP_GW_DIR;

/* 网关目录上下文（给 3 个 loader 共享） */
static gw_load_ctx_t s_gw_ctx;

bool app_gateway_running(void)
{
    return (s_gw_running != 0U);
}

const char *app_gateway_dir(void)
{
    return s_gw_dir;
}

int app_gateway_start(const char *dir)
{
    int rc;
    gateway_config_t cfg;

    if (dir == NULL || dir[0] == '\0') {
        dir = APP_GW_DIR;
    }
    str_copy(s_gw_dir, sizeof(s_gw_dir), dir);

    memset(&cfg, 0, sizeof(cfg));
    cfg.dir            = s_gw_dir;
    cfg.links_loader   = gw_links_loader;
    cfg.links_user     = &s_gw_ctx;
    cfg.devices_loader = gw_devices_loader;
    cfg.devices_user   = &s_gw_ctx;
    cfg.model_loader   = gw_model_loader;
    cfg.model_user     = &s_gw_ctx;
    s_gw_ctx.dir = s_gw_dir;

    rc = gateway_init(&cfg);
    if (rc != GATEWAY_OK) {
        LOG_E("gateway", "init failed (%d)", rc);
        return -1;
    }

    rc = gateway_load();
    if (rc != GATEWAY_OK && rc != GATEWAY_ERR_MODEL) {
        LOG_E("gateway", "load failed (%d)", rc);
        return -1;
    }
    rc = gateway_start();
    if (rc != GATEWAY_OK) {
        LOG_E("gateway", "start failed (%d)", rc);
        return -1;
    }
    s_gw_running = 1U;
    LOG_I("gateway", "service started (dir=%s)", dir);
    return 0;
}

void app_gateway_stop(void)
{
    gateway_stop();
    s_gw_running = 0U;
}

int app_gateway_init(void)
{
    return app_gateway_start(APP_GW_DIR);
}

void app_gateway_deinit(void)
{
    app_gateway_stop();
}

/* ============================== 命令 ============================== */

static int cmd_gws(cmd_ctx_t *ctx, const char *args)
{
    char abuf[128];
    char *argv[4];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 4);
    const char *sub = (argc >= 1) ? argv[0] : NULL;

    if (sub == NULL || str_icmp(sub, "status")) {
        char buf[256];

        (void)gateway_status(buf, sizeof(buf));
        cmd_printf(ctx, "%s\n", buf);
        return 0;
    }
    if (str_icmp(sub, "start")) {
        const char *dir = (argc >= 2) ? argv[1] : APP_GW_DIR;

        if (app_gateway_start(dir) != 0) {
            cmd_printf(ctx, "gws: start failed\n");
            return -1;
        }
        cmd_printf(ctx, "gws: started (dir=%s)\n", dir);
        return 0;
    }
    if (str_icmp(sub, "stop")) {
        app_gateway_stop();
        cmd_printf(ctx, "gws: stopped\n");
        return 0;
    }
    cmd_printf(ctx, "usage: gws [start [dir]|stop|status]\n");
    return -1;
}

static const cmd_t s_gws_def = {
    "gws", "gateway service: start [dir]/stop/status",
    cmd_gws, NULL, NULL, NULL, NULL
};

int app_gateway_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (cmd_register(&s_gws_def) == 0) ? 0 : -1;
}
