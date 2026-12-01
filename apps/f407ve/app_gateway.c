/*
 * app_gateway.c - STM32F407VE 采集网关 JSON loader
 *
 * 与 apps/shell/app_gateway.c 等价：读 VFS 下的 links/devices/{product_id}.json，
 * 通过 gateway_register_*_loader 注册到核心层。
 *
 * f407ve 由 gateway_cmd（gw load/start）触发网关运行，
 * 这里只提供 loader 注册 + 初始化入口。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "gateway_config.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_thing.h"
#include "log.h"
#include "ros.h"
#include "strings.h"
#include "var.h"
#include "var_json.h"
#include "var_json_file.h"

#include <string.h>

/* ============================== Loader 实现 ============================== */

typedef struct {
    const char *dir;
    char        sb[GATEWAY_JSON_MAX];
} gw_load_ctx_t;

static int gw_links_loader(void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    uint32_t i;

    var_init(&root);
    if (ctx == NULL) return GATEWAY_ERR_PARAM;
    str_printf(path, sizeof(path), "%s/links.json", ctx->dir);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) { var_free(&root); return GATEWAY_ERR_JSON; }
    for (i = 0U; i < var_array_size(&root); i++) {
        if (gateway_master_add(var_array_get(&root, i)) == NULL) {
            var_free(&root); return GATEWAY_ERR_LIMIT;
        }
    }
    var_free(&root);
    return GATEWAY_OK;
}

static int gw_devices_loader(void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    uint32_t i;

    var_init(&root);
    if (ctx == NULL) return GATEWAY_ERR_PARAM;
    str_printf(path, sizeof(path), "%s/devices.json", ctx->dir);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) { var_free(&root); return GATEWAY_ERR_JSON; }
    for (i = 0U; i < var_array_size(&root); i++) {
        const var_t *it = var_array_get(&root, i);
        const var_t *lv = var_object_get(it, "link_id");
        const char *link_id = (lv && lv->type == VAR_STRING) ? lv->value.s : NULL;
        gateway_master_t *m = (link_id) ? gateway_master_find(link_id) : NULL;
        if (m == NULL) m = gateway_master_at(0U);
        if (m == NULL || gateway_dev_add(m, it) == NULL) {
            var_free(&root); return GATEWAY_ERR_LIMIT;
        }
    }
    var_free(&root);
    return GATEWAY_OK;
}

static gateway_model_t *gw_model_loader(const char *product_id, void *user)
{
    gw_load_ctx_t *ctx = (gw_load_ctx_t *)user;
    char path[GATEWAY_PATH_MAX];
    var_t root;
    gateway_model_t *m;

    if (product_id == NULL || ctx == NULL) return NULL;
    m = gateway_model_find(product_id);
    if (m != NULL) return m;
    var_init(&root);
    str_printf(path, sizeof(path), "%s/%s.json", ctx->dir, product_id);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) return NULL;
    m = gateway_model_from_var(product_id, &root);
    var_free(&root);
    return m;
}

/* ============================== 初始化 ============================== */

static gw_load_ctx_t s_ctx;

int app_gateway_init(void)
{
    gateway_config_t cfg;

    s_ctx.dir = GATEWAY_DEFAULT_DIR;
    memset(&cfg, 0, sizeof(cfg));
    cfg.dir            = s_ctx.dir;
    cfg.links_loader   = gw_links_loader;
    cfg.links_user     = &s_ctx;
    cfg.devices_loader = gw_devices_loader;
    cfg.devices_user   = &s_ctx;
    cfg.model_loader   = gw_model_loader;
    cfg.model_user     = &s_ctx;

    gateway_init(&cfg);
    LOG_I("gw", "JSON loader registered (dir=%s)", s_ctx.dir);
    return 0;
}

void app_gateway_deinit(void) {}
