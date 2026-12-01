/*
 * app_gateway.c - PC Shell 的采集网关服务（本机模拟设备 + 网关采集）
 *
 * 流程：
 *   app_gateway_init()
 *     -> 启动 Modbus TCP 模拟设备（app_modbus_server，端口 15020）
 *     -> 启动模拟数据刷新任务（温度/湿度/电压/电流随时间变化）
 *     -> gateway_init(dir) + gateway_load() + gateway_start()
 *          读取 <dir>/links.json、devices.json、{product_id}.json
 *          建立连接、周期轮询采集、按配置上报
 *
 * 模拟设备的寄存器映射（保持寄存器区，与 gw/demo-meter.json 对应）：
 *   HR0      温度     int16   0.1℃     250 + 波动
 *   HR1      湿度     uint16  0.1%RH   600 + 波动
 *   HR2..3   电压     float32 (小端)
 *   HR4..5   电流     float32 (小端)
 *   HR8      继电器   bit0
 *   HR9      状态字   uint16
 */

#include "app_gateway.h"

#include "app_modbus_server.h"
#include "gateway.h"
#include "gateway_config.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_thing.h"
#include "log.h"
#include "modbus.h"
#include "ros.h"
#include "roshell_cmd.h"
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

/* ============================== 模拟设备 ============================== */

#define APP_GW_SIM_MAX_CLIENTS  4U
#define APP_GW_SIM_REGS         16U     /* 模拟寄存器数量 */
#define APP_GW_SIM_STACK        4096U
#define APP_GW_SIM_PRIO         4U
#define APP_GW_SIM_PERIOD_MS    1000U   /* 模拟量刷新周期 */

static uint16_t s_sim_regs[APP_GW_SIM_REGS];
static ros_task_t s_sim_task;
static uint8_t s_sim_stack[APP_GW_SIM_STACK];
static app_modbus_server_t *s_sim_srv;

/* 把 float 按 Modbus 小端浮点（低字在前）写入两个寄存器 */
static void sim_set_float(uint16_t *regs, uint16_t idx, float f)
{
    uint32_t bits;

    memcpy(&bits, &f, sizeof(bits));
    regs[idx] = (uint16_t)(bits & 0xFFFFU);
    regs[idx + 1U] = (uint16_t)((bits >> 16) & 0xFFFFU);
}

/* FC03 / FC04：读模拟寄存器 */
static int sim_read_regs(uint16_t addr, uint16_t qty, uint16_t *regs, void *user)
{
    uint16_t i;

    (void)user;
    if (regs == NULL || (uint32_t)addr + qty > APP_GW_SIM_REGS) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        regs[i] = s_sim_regs[addr + i];
    }
    return 0;
}

/* FC06 / FC10：写模拟寄存器（直接落到数组，便于联调） */
static int sim_write_regs(uint16_t addr, const uint16_t *regs, uint16_t qty,
                          void *user)
{
    uint16_t i;

    (void)user;
    if (regs == NULL || (uint32_t)addr + qty > APP_GW_SIM_REGS) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        s_sim_regs[addr + i] = regs[i];
    }
    return 0;
}

static const modbus_slave_if_t s_sim_iface = {
    .read_coils = NULL,
    .read_discrete = NULL,
    .read_holding = sim_read_regs,
    .read_input = sim_read_regs,
    .write_coils = NULL,
    .write_regs = sim_write_regs,
    .user = NULL
};

/* 处理一条完整 ADU，返回响应长度（0 表示不回复） */
static uint32_t sim_handle_adu(const uint8_t *in, uint32_t in_len,
                               uint8_t *out, uint32_t out_cap,
                               void *conn_data, void *user)
{
    modbus_slave_if_t iface = s_sim_iface;
    uint32_t out_len = 0U;

    (void)conn_data;
    (void)user;
    if (in_len < MODBUS_TCP_MBAP_LEN + 2U) {
        return 0U;
    }
    /* 单元标识按请求原样接受 */
    if (modbus_slave_process(MODBUS_TCP, in[6], &iface, in, in_len,
                             out, out_cap, &out_len) != 0) {
        return 0U;
    }
    return out_len;
}

/* 模拟量刷新任务：让寄存器随时间变化，便于观察轮询效果 */
static void sim_task_entry(void *arg)
{
    uint32_t tick = 0U;
    float f;

    (void)arg;
    for (;;) {
        tick++;
        s_sim_regs[0] = (uint16_t)(250U + (tick % 20U));       /* 温度 25.0~26.9 */
        s_sim_regs[1] = (uint16_t)(600U + (tick % 10U));       /* 湿度 60.0~60.9 */
        f = 220.5f + (float)(tick % 5U) * 0.1f;
        sim_set_float(s_sim_regs, 2U, f);                      /* 电压 */
        f = 1.25f + (float)(tick % 3U) * 0.05f;
        sim_set_float(s_sim_regs, 4U, f);                      /* 电流 */
        s_sim_regs[8] = 0x0001U;                               /* 继电器 ON */
        s_sim_regs[9] = (uint16_t)(tick % 3U);                 /* 状态字 */
        ros_sleep_ms(APP_GW_SIM_PERIOD_MS);
    }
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
    int rc;

    /* 1) 本机模拟设备（Modbus TCP 从站，独立端口） */
    s_sim_srv = app_modbus_server_open(APP_GW_SIM_PORT, APP_GW_SIM_MAX_CLIENTS,
                                       0U, sim_handle_adu, NULL);
    if (s_sim_srv == NULL) {
        LOG_E("gateway", "sim device listen failed (port %u)",
              (unsigned)APP_GW_SIM_PORT);
    } else {
        if (ros_task_create(&s_sim_task, "gw_sim", APP_GW_SIM_PRIO,
                            sim_task_entry, NULL, s_sim_stack,
                            sizeof(s_sim_stack)) != ROS_OK) {
            LOG_E("gateway", "sim task create failed");
        }
        LOG_I("gateway", "sim modbus-tcp device on 127.0.0.1:%u",
              (unsigned)APP_GW_SIM_PORT);
    }

    /* 2) 网关服务（模拟设备没起来也能连外部设备） */
    rc = app_gateway_start(APP_GW_DIR);
    return rc;
}

void app_gateway_deinit(void)
{
    app_gateway_stop();
    app_modbus_server_close(s_sim_srv);
    s_sim_srv = NULL;
}

/* ============================== 命令 ============================== */

static int cmd_gws(roshell_t *rs, int argc, char **argv,
                   const rs_args_parsed_t *parsed, void *user)
{
    /* 与其它命令一致：argv[0] 是命令名，argv[1] 是子命令，argv[2] 是参数 */
    const char *sub = (argc > 1) ? argv[1] : NULL;

    (void)rs;
    (void)parsed;
    (void)user;

    if (sub == NULL || str_icmp(sub, "status")) {
        char buf[256];

        (void)gateway_status(buf, sizeof(buf));
        ros_puts(buf);
        return 0;
    }
    if (str_icmp(sub, "start")) {
        const char *dir = (argc > 2) ? argv[2] : APP_GW_DIR;

        if (app_gateway_start(dir) != 0) {
            ros_puts("gws: start failed");
            return -1;
        }
        ros_printf("gws: started (dir=%s)\n", dir);
        return 0;
    }
    if (str_icmp(sub, "stop")) {
        app_gateway_stop();
        ros_puts("gws: stopped");
        return 0;
    }
    if (str_icmp(sub, "sim")) {
        uint32_t i;

        ros_printf("sim regs (%u):\n", (unsigned)APP_GW_SIM_REGS);
        for (i = 0U; i < APP_GW_SIM_REGS; i++) {
            ros_printf("  HR%-2u = %-5u (0x%04X)\n", (unsigned)i,
                       (unsigned)s_sim_regs[i], (unsigned)s_sim_regs[i]);
        }
        return 0;
    }
    ros_puts("usage: gws [start [dir]|stop|status|sim]");
    return -1;
}

static const rs_cmd_t s_gws_def = {
    "gws", "gateway service: start [dir]/stop/status/sim",
    NULL, NULL, NULL, 0U, cmd_gws, NULL, NULL, NULL, NULL
};

int app_gateway_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (rs_cmd_register(&s_gws_def) == 0) ? 0 : -1;
}
