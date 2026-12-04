/*
 * app_gateway.c - STM32F103CBT6 采集网关（config 二进制 loader）
 *
 * 从 config 子系统（boot_kv）读取 links / devices / model 的二进制格式，
 * 反序列化成 var_t 后调 gateway 核心层接口。
 */

#include "app_gateway.h"
#include "gateway.h"
#include "gateway_link.h"
#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway_thing.h"
#include "log.h"

#include "config.h"
#include "var.h"
#include "ros.h"
#include "strconv.h"
#include "strings.h"

#include <string.h>

/* ============================== 二进制格式 ============================== */

#define GW_LNK_KIND_TCP   1U
#define GW_LNK_KIND_RTU   2U

/* 设备表二进制容器上限（核心层设备表是动态 vec，这里只限制单次配置条数） */
#define GATEWAY_MAX_DEVICES 16U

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

/* ============================== var_t 构造辅助 ============================== */

static void v_put_str(var_t *obj, const char *key, const char *s)
{
    (void)var_object_put_str(obj, key, s);
}

static void v_put_u32(var_t *obj, const char *key, uint32_t val)
{
    (void)var_object_put_uint32(obj, key, val);
}

static void v_put_u16(var_t *obj, const char *key, uint16_t val)
{
    (void)var_object_put_uint16(obj, key, val);
}

/* ============================== links loader ============================== */

static int gw_links_loader(void *user)
{
    gw_links_bin_t bin;
    uint32_t len = 0U;
    uint8_t i;

    (void)user;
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
        var_t obj;

        (void)var_init(&obj);
        (void)var_object_new(&obj);
        v_put_str(&obj, "id", lb->id);
        if (lb->kind == GW_LNK_KIND_RTU) {
            v_put_str(&obj, "type", "serial");
            v_put_str(&obj, "uart", lb->host);
            v_put_u32(&obj, "baudrate", lb->baudrate);
            v_put_u16(&obj, "parity", lb->parity);
            v_put_u16(&obj, "stop_bits", lb->stop_bits);
        } else {
            v_put_str(&obj, "type", "tcp");
            v_put_str(&obj, "host", lb->host);
            v_put_u16(&obj, "port", lb->port);
        }
        v_put_u16(&obj, "timeout_ms", lb->timeout_ms);
        v_put_u16(&obj, "gap_ms", lb->gap_ms);

        if (gateway_master_add(&obj) == NULL) {
            var_free(&obj);
            return GATEWAY_ERR_LIMIT;
        }
        var_free(&obj);
    }
    return GATEWAY_OK;
}

/* ============================== devices loader ============================== */

static int gw_devices_loader(void *user)
{
    gw_devices_bin_t bin;
    uint32_t len = 0U;
    uint8_t i;

    (void)user;
    memset(&bin, 0, sizeof(bin));
    if (config_load_raw(APP_CFG_KEY_GW_DEVICES, &bin, sizeof(bin), &len)
            != CONFIG_OK || len != sizeof(bin)) {
        LOG_W("gw", "devices config missing");
        return GATEWAY_OK;
    }

    for (i = 0U; i < bin.count && i < GATEWAY_MAX_DEVICES; i++) {
        const gw_device_bin_t *db = &bin.items[i];
        gateway_master_t *m = NULL;
        var_t obj;

        if (db->link_id[0] != '\0') {
            m = gateway_master_find(db->link_id);
        }
        if (m == NULL) {
            m = gateway_master_at(0U);
        }
        if (m == NULL) {
            break;
        }

        (void)var_init(&obj);
        (void)var_object_new(&obj);
        v_put_str(&obj, "id", db->id);
        v_put_str(&obj, "product_id", db->product_id);
        v_put_str(&obj, "link_id", db->link_id);

        /* address: var_string, 支持 "H1"/"1" 等写法，gateway_dev_add 自己 parse */
        {
            char addr_str[8];
            (void)str_printf(addr_str, sizeof(addr_str), "%u", (unsigned)db->address);
            v_put_str(&obj, "address", addr_str);
        }

        if (db->interval > 0U) {
            v_put_u16(&obj, "interval", db->interval);
        }

        if (gateway_dev_add(m, &obj) == NULL) {
            var_free(&obj);
            return GATEWAY_ERR_LIMIT;
        }
        var_free(&obj);
    }
    return GATEWAY_OK;
}

/* ============================== model loader ============================== */

/*
 * model_loader 比较复杂（物模型定义 + 属性 + pollers + 自动生成）。
 * 简化版：config 里存的是完整的 JSON 文本（最大 GATEWAY_JSON_MAX），
 * 直接用 var_json 解析后调用 gateway_model_from_var。
 * 后续可升级为紧凑二进制格式。
 */
static gateway_model_t *gw_model_loader(const char *product_id, void *user)
{
    static const char *const model_keys[3] = {
        APP_CFG_KEY_GW_MODEL1, APP_CFG_KEY_GW_MODEL2, APP_CFG_KEY_GW_MODEL3
    };
    const char *key;
    char *json;
    char *arena;
    uint32_t index;
    uint32_t len;
    int rc;
    var_t root;
    gateway_model_t *m;

    (void)user;
    if (product_id == NULL || product_id[0] == '\0') {
        return NULL;
    }

    /* pid（十进制字符串）-> KV key 映射：1->gw.model1, 2->gw.model2, 3->gw.model3 */
    if (!strconv_to_uint(product_id, &index) || index < 1U || index > 3U) {
        return NULL;
    }
    key = model_keys[index - 1U];

    /* JSON 文本放堆上：GATEWAY_JSON_MAX 远超 app 任务栈（1KB） */
    json = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (json == NULL) {
        return NULL;
    }
    memset(json, 0, GATEWAY_JSON_MAX);
    rc = config_load_raw(key, json, GATEWAY_JSON_MAX, NULL);
    if (rc != CONFIG_OK || json[0] == '\0') {
        /* 无配置：无法加载模型 */
        LOG_W("gw", "model %s not in config", product_id);
        ros_mem_free(json);
        return NULL;
    }

    /* 解析后的字符串都落在 arena，按实际文本长度分配即可 */
    len = (uint32_t)strlen(json);
    arena = (char *)ros_mem_malloc(len + 1U);
    if (arena == NULL) {
        ros_mem_free(json);
        return NULL;
    }
    (void)var_init(&root);
    if (!var_from_json_ex(json, &root, arena, len + 1U)) {
        ros_mem_free(arena);
        ros_mem_free(json);
        return NULL;
    }
    ros_mem_free(json);                 /* 文本只在解析期需要 */

    m = gateway_model_from_var(product_id, &root);
    var_free(&root);
    ros_mem_free(arena);
    return m;
}

/* ============================== 公开 API ============================== */

static uint8_t s_inited;

int app_gateway_init(void)
{
    gateway_config_t cfg;

    if (s_inited) {
        return 0;
    }

    /* 只注册三类 loader，不触发 gateway_load/start；
     * 真正采集由应用层在需要时调用 gateway_load/start。 */
    memset(&cfg, 0, sizeof(cfg));
    cfg.dir            = "/cfg";
    cfg.links_loader   = gw_links_loader;
    cfg.devices_loader = gw_devices_loader;
    cfg.model_loader   = gw_model_loader;
    if (gateway_init(&cfg) != GATEWAY_OK) {
        LOG_E("gw", "init failed");
        return -1;
    }

    s_inited = 1U;
    LOG_I("gw", "loader ready (config binary)");
    return 0;
}
