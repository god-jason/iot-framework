/*
 * app_gateway.c - PC Shell 的采集网关服务
 *
 * 流程：
 *   app_gateway_init()
 *     -> gateway_init(dir) + gateway_load() + gateway_start()
 *          读取 <dir>/links.json、devices.json、{pid}.json
 *          建立字节流与主站、注册物模型、周期轮询采集、按配置上报
 *
 * 字节流由本文件创建（uart_stream / net_stream）后交给
 * gateway_master_create()；gateway 核心层不关心串口/网络类型。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "gateway_config.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "thing.h"
#include "uart_stream.h"
#include "net_stream.h"
#include "hal_uart.h"
#include "log.h"
#include "ros.h"
#include "command.h"
#include "strconv.h"
#include "strings.h"
#include "var.h"
#include "var_json.h"
#include "var_json_file.h"

#include <stdio.h>
#include <string.h>

/* 板级可选钩子：未实现时 RTU 链路不可用（TCP 不受影响） */
extern hal_uart_t *board_shell_uart(void) __attribute__((weak));
extern hal_uart_t *board_uart_by_name(const char *name) __attribute__((weak));

#define APP_GW_MODEL_MAX 16U

typedef struct {
    char             id[GATEWAY_ID_MAX];
    gateway_master_t *m;
} gw_link_map_t;

/* app_gateway.c 专属的 loader user */
typedef struct {
    const char *dir;
    char        sb[GATEWAY_JSON_MAX];
    uart_stream_t uarts[GATEWAY_MAX_LINKS];
    net_stream_t  nets[GATEWAY_MAX_LINKS];
    uint8_t       uart_n;
    uint8_t       net_n;
    gw_link_map_t map[GATEWAY_MAX_LINKS];
    uint8_t       map_n;
    thing_model_t models[APP_GW_MODEL_MAX];
    uint8_t       model_n;
} gw_load_ctx_t;

/* ============================== 小工具 ============================== */

static const char *v_obj_str(const var_t *obj, const char *key)
{
    const var_t *v = var_object_get(obj, key);

    return (v != NULL && v->type == VAR_STRING) ? v->value.s : NULL;
}

static double v_obj_num(const var_t *obj, const char *key, double def)
{
    const var_t *v = var_object_get(obj, key);

    if (v == NULL) {
        return def;
    }
    switch (v->type) {
    case VAR_INT32:
        return (double)v->value.i32;
    case VAR_UINT32:
        return (double)v->value.u32;
    case VAR_FLOAT32:
        return (double)v->value.f32;
    case VAR_FLOAT64:
        return v->value.f64;
    case VAR_INT16:
        return (double)v->value.i16;
    case VAR_UINT16:
        return (double)v->value.u16;
    default:
        return def;
    }
}

/* "1" / "0x02" / "H0012" 等地址写法（前缀只表示寄存器类型） */
static uint16_t parse_addr(const char *s)
{
    bool neg;
    uint64_t mag;

    if (s == NULL || !strconv_parse_int64(s, &neg, &mag) || neg || mag > 0xFFFFU) {
        return 1U;
    }
    return (uint16_t)mag;
}

/* RTU 帧间隔（3.5 字符时间，毫秒） */
static uint32_t rtu_gap_ms(uint32_t baud)
{
    if (baud == 0U) {
        baud = 9600U;
    }
    if (baud > 19200U) {
        return 2U;
    }
    return (38500U + baud - 1U) / baud;
}

static void gw_streams_close(gw_load_ctx_t *ctx)
{
    uint8_t i;

    for (i = 0U; i < ctx->uart_n; i++) {
        uart_stream_close(&ctx->uarts[i]);
    }
    for (i = 0U; i < ctx->net_n; i++) {
        net_stream_close(&ctx->nets[i]);
    }
    ctx->uart_n = 0U;
    ctx->net_n = 0U;
}

static gateway_master_t *gw_link_lookup(gw_load_ctx_t *ctx, const char *id)
{
    uint8_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < ctx->map_n; i++) {
        if (strcmp(ctx->map[i].id, id) == 0) {
            return ctx->map[i].m;
        }
    }
    return NULL;
}

/* 加载并注册物模型（同一 product_id 复用） */
static thing_model_t *gw_model_ensure(gw_load_ctx_t *ctx, const char *product_id)
{
    thing_model_t *m;
    char path[GATEWAY_PATH_MAX];

    if (product_id == NULL || product_id[0] == '\0') {
        return NULL;
    }
    m = thing_model_find(product_id);
    if (m != NULL) {
        return m;
    }
    if (ctx->model_n >= APP_GW_MODEL_MAX) {
        return NULL;
    }
    m = &ctx->models[ctx->model_n];
    memset(m, 0, sizeof(*m));
    (void)str_printf(path, sizeof(path), "%s/%s.json", ctx->dir, product_id);
    if (thing_model_from_json_file(m, product_id, path) != 0) {
        return NULL;
    }
    if (thing_model_register(m) != 0) {
        return NULL;
    }
    ctx->model_n++;
    return m;
}

/* ============================== Loader 实现 ============================== */

/* links_loader：读 <dir>/links.json，创建字节流与主站 */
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
    gw_streams_close(ctx);
    ctx->map_n = 0U;

    (void)str_printf(path, sizeof(path), "%s/links.json", ctx->dir);
    if (!var_from_json_file(path, &root, ctx->sb, sizeof(ctx->sb))) {
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        return GATEWAY_ERR_JSON;
    }
    for (i = 0U; i < var_array_size(&root); i++) {
        const var_t *it = var_array_get(&root, i);
        const char *id = v_obj_str(it, "id");
        const char *type = v_obj_str(it, "type");
        const char *uart_name = v_obj_str(it, "uart");
        uint32_t timeout_ms;
        uint32_t gap_ms;
        stream_t *io = NULL;
        gateway_master_t *m;
        var_t opts;

        if (ctx->map_n >= GATEWAY_MAX_LINKS) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
        timeout_ms = (uint32_t)v_obj_num(it, "timeout_ms",
                                         GATEWAY_DEFAULT_TIMEOUT);
        if (timeout_ms == 0U) {
            timeout_ms = GATEWAY_DEFAULT_TIMEOUT;
        }

        if ((type != NULL && (str_icmp(type, "serial") || str_icmp(type, "rtu"))) ||
            uart_name != NULL) {
            hal_uart_t *u = NULL;
            uint32_t baud = (uint32_t)v_obj_num(it, "baud", 9600);

            if (board_uart_by_name != NULL) {
                u = board_uart_by_name((uart_name != NULL) ? uart_name : "uart2");
            }
            if (u == NULL && board_shell_uart != NULL) {
                u = board_shell_uart();
            }
            if (u == NULL || ctx->uart_n >= GATEWAY_MAX_LINKS) {
                var_free(&root);
                return GATEWAY_ERR_BUS;
            }
            if (uart_stream_attach(&ctx->uarts[ctx->uart_n], u, timeout_ms) != 0) {
                var_free(&root);
                return GATEWAY_ERR_BUS;
            }
            io = &ctx->uarts[ctx->uart_n++].base;
            gap_ms = (uint32_t)v_obj_num(it, "gap_ms", (double)rtu_gap_ms(baud));
        } else {
            const char *host = v_obj_str(it, "host");
            uint16_t port = (uint16_t)v_obj_num(it, "port", 502);

            if (ctx->net_n >= GATEWAY_MAX_LINKS) {
                var_free(&root);
                return GATEWAY_ERR_LIMIT;
            }
            if (net_stream_open(&ctx->nets[ctx->net_n],
                                (host != NULL) ? host : "127.0.0.1", port,
                                timeout_ms) != 0) {
                var_free(&root);
                return GATEWAY_ERR_BUS;
            }
            io = &ctx->nets[ctx->net_n++].base;
            gap_ms = (uint32_t)v_obj_num(it, "gap_ms", 20.0);
        }

        (void)var_init(&opts);
        (void)var_object_new(&opts);
        (void)var_object_put_uint32(&opts, "timeout_ms", timeout_ms);
        (void)var_object_put_uint32(&opts, "gap_ms", gap_ms);
        m = gateway_master_create(io, "modbus", &opts);
        var_free(&opts);
        if (m == NULL) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
        str_copy(ctx->map[ctx->map_n].id, sizeof(ctx->map[ctx->map_n].id),
                 (id != NULL) ? id : "");
        ctx->map[ctx->map_n].m = m;
        ctx->map_n++;
    }
    var_free(&root);
    return GATEWAY_OK;
}

/* devices_loader：读 <dir>/devices.json，注册模型并挂载设备 */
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
    thing_model_reset();
    ctx->model_n = 0U;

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
        const char *id = v_obj_str(it, "id");
        const char *pid = v_obj_str(it, "product_id");
        const char *link_id = v_obj_str(it, "link_id");
        gateway_master_t *m = gw_link_lookup(ctx, link_id);
        device_t dev;

        if (id == NULL) {
            var_free(&root);
            return GATEWAY_ERR_JSON;
        }
        if (m == NULL) {
            m = gateway_master_at(0U);      /* 未指定链路：挂第一个主站 */
        }
        if (m == NULL) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
        (void)gw_model_ensure(ctx, pid);

        memset(&dev, 0, sizeof(dev));
        str_copy(dev.id, sizeof(dev.id), id);
        str_copy(dev.product_id, sizeof(dev.product_id), (pid != NULL) ? pid : "");
        {
            const char *s = v_obj_str(it, "platform_id");

            str_copy(dev.platform_id, sizeof(dev.platform_id),
                     (s != NULL) ? s : "");
        }
        {
            const char *s = v_obj_str(it, "extra");

            str_copy(dev.extra, sizeof(dev.extra), (s != NULL) ? s : "");
        }
        dev.address = parse_addr(v_obj_str(it, "address"));
        dev.disabled = (v_obj_num(it, "disabled", 0.0) != 0.0) ? 1U : 0U;
        dev.interval = (uint16_t)v_obj_num(it, "interval",
                                           GATEWAY_DEFAULT_PERIOD);
        if (dev.interval < 100U) {
            dev.interval = 100U;
        }
        if (gateway_master_attach(m, &dev) != GATEWAY_OK) {
            var_free(&root);
            return GATEWAY_ERR_LIMIT;
        }
    }
    var_free(&root);
    return GATEWAY_OK;
}

/* ============================== 网关服务 ============================== */

static uint8_t s_gw_running;
static char s_gw_dir[64] = APP_GW_DIR;

/* 网关目录上下文（给 loader 共享） */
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
    gw_streams_close(&s_gw_ctx);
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
