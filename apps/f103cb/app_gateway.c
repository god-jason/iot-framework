/*
 * app_gateway.c - STM32F103CBT6 采集网关（config 二进制 loader）
 *
 * 从 config 子系统（boot_kv）读取 links / devices / model 的二进制格式，
 * 创建字节流与主站、注册物模型、挂载设备。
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

#include "config.h"
#include "var.h"
#include "ros.h"
#include "strconv.h"
#include "strings.h"

#include <string.h>

/* 板级可选钩子：未实现时 RTU 链路不可用（TCP 不受影响） */
extern hal_uart_t *board_shell_uart(void) __attribute__((weak));
extern hal_uart_t *board_uart_by_name(const char *name) __attribute__((weak));

/* ============================== 二进制格式 ============================== */

#define GW_LNK_KIND_TCP   1U
#define GW_LNK_KIND_RTU   2U

#define GATEWAY_MAX_DEVICES 16U
#define APP_GW_MODEL_MAX    3U

typedef struct {
    uint8_t  kind;
    char     id[16];
    char     host[32];
    uint16_t port;
    uint8_t  uart_id;
    uint32_t baudrate;
    uint8_t  parity;
    uint8_t  stop_bits;
    uint16_t timeout_ms;
    uint16_t gap_ms;
} gw_link_bin_t;

typedef struct {
    uint8_t  count;
    gw_link_bin_t items[GATEWAY_MAX_LINKS];
} gw_links_bin_t;

typedef struct {
    char     id[16];
    char     product_id[GATEWAY_ID_MAX];
    char     link_id[16];
    uint8_t  address;
    uint16_t interval;
} gw_device_bin_t;

typedef struct {
    uint8_t  count;
    gw_device_bin_t items[GATEWAY_MAX_DEVICES];
} gw_devices_bin_t;

typedef struct {
    char              id[GATEWAY_ID_MAX];
    gateway_master_t *m;
} gw_link_map_t;

/* ============================== 运行上下文 ============================== */

static uart_stream_t s_uarts[GATEWAY_MAX_LINKS];
static net_stream_t  s_nets[GATEWAY_MAX_LINKS];
static uint8_t       s_uart_n;
static uint8_t       s_net_n;
static gw_link_map_t s_map[GATEWAY_MAX_LINKS];
static uint8_t       s_map_n;
static thing_model_t s_models[APP_GW_MODEL_MAX];
static uint8_t       s_model_n;

static void gw_streams_close(void)
{
    uint8_t i;

    for (i = 0U; i < s_uart_n; i++) {
        uart_stream_close(&s_uarts[i]);
    }
    for (i = 0U; i < s_net_n; i++) {
        net_stream_close(&s_nets[i]);
    }
    s_uart_n = 0U;
    s_net_n = 0U;
}

static gateway_master_t *gw_link_lookup(const char *id)
{
    uint8_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < s_map_n; i++) {
        if (strcmp(s_map[i].id, id) == 0) {
            return s_map[i].m;
        }
    }
    return NULL;
}

/* ============================== var_t 构造辅助 ============================== */

static void v_put_u32(var_t *obj, const char *key, uint32_t val)
{
    (void)var_object_put_uint32(obj, key, val);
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

/* ============================== links loader ============================== */

static int gw_links_loader(void *user)
{
    gw_links_bin_t bin;
    uint32_t len = 0U;
    uint8_t i;

    (void)user;
    gw_streams_close();
    s_map_n = 0U;

    memset(&bin, 0, sizeof(bin));
    if (config_load_raw(APP_CFG_KEY_GW_LINKS, &bin, sizeof(bin), &len)
            != CONFIG_OK || len != sizeof(bin)) {
        LOG_W("gw", "links config missing, using defaults");
        /* 默认：一条 RTU 链路，UART1 9600 8N1 */
        bin.count = 1U;
        bin.items[0].kind = GW_LNK_KIND_RTU;
        str_copy(bin.items[0].id, sizeof(bin.items[0].id), "uart1");
        str_copy(bin.items[0].host, sizeof(bin.items[0].host), "UART1");
        bin.items[0].uart_id = 1U;
        bin.items[0].baudrate = 9600U;
        bin.items[0].parity = 0U;
        bin.items[0].stop_bits = 0U;
        bin.items[0].timeout_ms = 500U;
        bin.items[0].gap_ms = 50U;
        (void)config_save_raw(APP_CFG_KEY_GW_LINKS, &bin, sizeof(bin));
    }

    for (i = 0U; i < bin.count && i < GATEWAY_MAX_LINKS; i++) {
        const gw_link_bin_t *lb = &bin.items[i];
        uint32_t timeout_ms = lb->timeout_ms;
        uint32_t gap_ms;
        stream_t *io = NULL;
        gateway_master_t *m;
        var_t opts;

        if (timeout_ms == 0U) {
            timeout_ms = GATEWAY_DEFAULT_TIMEOUT;
        }
        if (lb->kind == GW_LNK_KIND_RTU) {
            hal_uart_t *u = NULL;

            if (board_uart_by_name != NULL) {
                u = board_uart_by_name(lb->host);
            }
            if (u == NULL && board_shell_uart != NULL) {
                u = board_shell_uart();
            }
            if (u == NULL || s_uart_n >= GATEWAY_MAX_LINKS) {
                return GATEWAY_ERR_BUS;
            }
            if (uart_stream_attach(&s_uarts[s_uart_n], u, timeout_ms) != 0) {
                return GATEWAY_ERR_BUS;
            }
            io = &s_uarts[s_uart_n++].base;
            gap_ms = (lb->gap_ms != 0U) ? lb->gap_ms
                                        : rtu_gap_ms(lb->baudrate);
        } else {
            if (s_net_n >= GATEWAY_MAX_LINKS) {
                return GATEWAY_ERR_LIMIT;
            }
            if (net_stream_open(&s_nets[s_net_n], lb->host, lb->port,
                                timeout_ms) != 0) {
                return GATEWAY_ERR_BUS;
            }
            io = &s_nets[s_net_n++].base;
            gap_ms = (lb->gap_ms != 0U) ? lb->gap_ms : 20U;
        }

        (void)var_init(&opts);
        (void)var_object_new(&opts);
        v_put_u32(&opts, "timeout_ms", timeout_ms);
        v_put_u32(&opts, "gap_ms", gap_ms);
        m = gateway_master_create(io, "modbus", &opts);
        var_free(&opts);
        if (m == NULL) {
            return GATEWAY_ERR_LIMIT;
        }
        str_copy(s_map[s_map_n].id, sizeof(s_map[s_map_n].id), lb->id);
        s_map[s_map_n].m = m;
        s_map_n++;
    }
    return GATEWAY_OK;
}

/* ============================== model loader ============================== */

/*
 * 物模型存的是完整 JSON 文本（最大 GATEWAY_JSON_MAX），
 * 用 thing_model_from_json_text 直接解析并注册。
 * pid（十进制字符串）-> KV key：1->gw.model1, 2->gw.model2, 3->gw.model3。
 */
static thing_model_t *gw_model_ensure(const char *product_id)
{
    static const char *const model_keys[APP_GW_MODEL_MAX] = {
        APP_CFG_KEY_GW_MODEL1, APP_CFG_KEY_GW_MODEL2, APP_CFG_KEY_GW_MODEL3
    };
    thing_model_t *m;
    char *json;
    uint32_t index;
    int rc;

    if (product_id == NULL || product_id[0] == '\0') {
        return NULL;
    }
    m = thing_model_find(product_id);
    if (m != NULL) {
        return m;
    }
    if (!strconv_to_uint(product_id, &index) ||
        index < 1U || index > APP_GW_MODEL_MAX ||
        s_model_n >= APP_GW_MODEL_MAX) {
        return NULL;
    }

    /* JSON 文本放堆上：GATEWAY_JSON_MAX 远超 app 任务栈（1KB） */
    json = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (json == NULL) {
        return NULL;
    }
    memset(json, 0, GATEWAY_JSON_MAX);
    rc = config_load_raw(model_keys[index - 1U], json, GATEWAY_JSON_MAX, NULL);
    if (rc != CONFIG_OK || json[0] == '\0') {
        LOG_W("gw", "model %s not in config", product_id);
        ros_mem_free(json);
        return NULL;
    }

    m = &s_models[s_model_n];
    memset(m, 0, sizeof(*m));
    if (thing_model_from_json_text(m, product_id, json) != 0) {
        ros_mem_free(json);
        return NULL;
    }
    ros_mem_free(json);
    if (thing_model_register(m) != 0) {
        return NULL;
    }
    s_model_n++;
    return m;
}

/* ============================== devices loader ============================== */

static int gw_devices_loader(void *user)
{
    gw_devices_bin_t bin;
    uint32_t len = 0U;
    uint8_t i;

    (void)user;
    thing_model_reset();
    s_model_n = 0U;

    memset(&bin, 0, sizeof(bin));
    if (config_load_raw(APP_CFG_KEY_GW_DEVICES, &bin, sizeof(bin), &len)
            != CONFIG_OK || len != sizeof(bin)) {
        LOG_W("gw", "devices config missing");
        return GATEWAY_OK;
    }

    for (i = 0U; i < bin.count && i < GATEWAY_MAX_DEVICES; i++) {
        const gw_device_bin_t *db = &bin.items[i];
        gateway_master_t *m = gw_link_lookup(db->link_id);
        device_t dev;

        if (m == NULL) {
            m = gateway_master_at(0U);
        }
        if (m == NULL) {
            break;
        }
        (void)gw_model_ensure(db->product_id);

        memset(&dev, 0, sizeof(dev));
        str_copy(dev.id, sizeof(dev.id), db->id);
        str_copy(dev.product_id, sizeof(dev.product_id), db->product_id);
        dev.address = (db->address != 0U) ? db->address : 1U;
        dev.interval = (db->interval >= 100U) ? db->interval
                                              : GATEWAY_DEFAULT_PERIOD;
        if (gateway_master_attach(m, &dev) != GATEWAY_OK) {
            return GATEWAY_ERR_LIMIT;
        }
    }
    return GATEWAY_OK;
}

/* ============================== 公开 API ============================== */

static uint8_t s_inited;

int app_gateway_init(void)
{
    gateway_config_t cfg;

    if (s_inited) {
        return 0;
    }

    /* 只注册 loader，不触发 gateway_load/start；
     * 真正采集由应用层在需要时调用 gateway_load/start。 */
    memset(&cfg, 0, sizeof(cfg));
    cfg.dir            = "/cfg";
    cfg.links_loader   = gw_links_loader;
    cfg.devices_loader = gw_devices_loader;
    if (gateway_init(&cfg) != GATEWAY_OK) {
        LOG_E("gw", "init failed");
        return -1;
    }

    s_inited = 1U;
    LOG_I("gw", "loader ready (config binary)");
    return 0;
}

void app_gateway_deinit(void)
{
    gw_streams_close();
}
