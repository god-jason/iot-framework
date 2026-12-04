/*
 * app_gateway.c - PC Shell 的采集网关服务
 *
 * 网关加载/采集/上报全部在 src/gateway 内完成，本文件只负责：
 *   - 启动/停止服务；
 *   - 注册 gws 调试命令。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "log.h"
#include "strings.h"
#include "command.h"

static uint8_t s_gw_running;

bool app_gateway_running(void)
{
    return (s_gw_running != 0U);
}

int app_gateway_start(void)
{
    int rc;

    rc = gateway_init();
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
    LOG_I("gateway", "service started (dir=%s)", GATEWAY_DEFAULT_DIR);
    return 0;
}

void app_gateway_stop(void)
{
    gateway_stop();
    s_gw_running = 0U;
}

int app_gateway_init(void)
{
    return app_gateway_start();
}

void app_gateway_deinit(void)
{
    gateway_unload();
    s_gw_running = 0U;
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
        if (app_gateway_start() != 0) {
            cmd_printf(ctx, "gws: start failed\n");
            return -1;
        }
        cmd_printf(ctx, "gws: started\n");
        return 0;
    }
    if (str_icmp(sub, "stop")) {
        app_gateway_stop();
        cmd_printf(ctx, "gws: stopped\n");
        return 0;
    }
    cmd_printf(ctx, "usage: gws [start|stop|status]\n");
    return -1;
}

static const cmd_t s_gws_def = {
    "gws", "gateway service: start/stop/status",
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
