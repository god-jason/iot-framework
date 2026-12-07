/*
 * gateway.c - 采集网关主入口
 *
 * 加载流程：
 *   1) gateway_load_link()     解析链路（links.json / config）
 *   2) 每条链路创建字节流与主站（gateway_master_create）
 *   3) gateway_load_model()    按设备 product_id 加载并注册物模型
 *   4) gateway_load_devices()  解析设备并按 link_id 挂载到主站
 *
 * 全局索引：
 *   s_masters : link_id -> gateway_master_t*
 *   s_devices : device_id -> gateway_dev_t*
 */

#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "strconv.h"
#include "var.h"
#include "config.h"
#include "uart_stream.h"
#include "hal_uart.h"
#include "log.h"

#ifdef FS_ENABLE
#include "var_json_file.h"
#endif

#include <string.h>

/* ============================== 单例状态 ============================== */

static uint32_t s_report_period_ms;
static uint8_t  s_report_max_points;
static bool     s_inited;
static bool     s_loaded;

static ros_task_t *s_task;
static volatile bool s_stop;
static uint32_t s_report_at;

/* 采集任务启动同步：加载在任务上下文执行，调用方等待完成 */
static volatile bool s_start_done;
static volatile int  s_start_result;

/* 解析出的链路（link_t） */
static vec_t s_links;
static bool  s_links_ready;

/* 运行期索引 */
static map_t s_masters;               /* link_id -> gateway_master_t* */
static map_t s_devices;               /* device_id -> gateway_dev_t* */
static bool  s_maps_ready;

/* 本模块加载的物模型池（堆分配，注册到 thing 全局表） */
static vec_t s_models;                /* thing_model_t* */
static bool  s_models_ready;

/* 字节流池（地址稳定，交给主站后由本模块关闭） */
static uart_stream_t s_uarts[GATEWAY_MAX_LINKS];
static uint8_t       s_uart_n;

/* config 二进制块 */
typedef struct {
    uint16_t count;
    link_t   items[GATEWAY_MAX_LINKS];
} gw_links_blob_t;

typedef struct {
    uint16_t count;
    device_t items[GATEWAY_MAX_DEVICES];
} gw_devices_blob_t;

/* ============================== 小工具 ============================== */

static void maps_ensure(void)
{
    if (!s_maps_ready) {
        (void)map_init(&s_masters);
        (void)map_init(&s_devices);
        s_maps_ready = true;
    }
}

static void links_ensure(void)
{
    if (!s_links_ready) {
        (void)vec_init(&s_links, (uint32_t)sizeof(link_t), 0U);
        s_links_ready = true;
    }
}

static void models_ensure(void)
{
    if (!s_models_ready) {
        (void)vec_init(&s_models, (uint32_t)sizeof(thing_model_t *), 0U);
        s_models_ready = true;
    }
}

#ifdef FS_ENABLE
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
    case VAR_INT8:
        return (double)v->value.i8;
    case VAR_UINT8:
        return (double)v->value.u8;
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

/* ============================== link/device 解析 ============================== */

static uint16_t link_parity_from(const var_t *v)
{
    if (v != NULL) {
        if (v->type == VAR_STRING) {
            const char *s = v->value.s;

            if (str_icmp(s, "E") || str_icmp(s, "even")) {
                return LINK_PARITY_EVEN;
            }
            if (str_icmp(s, "O") || str_icmp(s, "odd")) {
                return LINK_PARITY_ODD;
            }
        } else {
            int32_t p;

            if (var_to_int32(v, &p)) {
                return (uint16_t)p;
            }
        }
    }
    return LINK_PARITY_NONE;
}

static void link_from_var(const var_t *obj, link_t *l)
{
    const char *s;
    const var_t *pv;

    link_t_defaults(l);
    s = v_obj_str(obj, "id");
    if (s != NULL) {
        str_copy(l->id, sizeof(l->id), s);
    }
    /* protocol：字符串按名字匹配，数字直接取枚举值 */
    pv = var_object_get(obj, "protocol");
    if (pv != NULL) {
        if (pv->type == VAR_STRING) {
            const char *name = pv->value.s;

            if (str_icmp(name, "modbus")) {
                l->protocol = LINK_PROTO_MODBUS;
            } else if (str_icmp(name, "dlt645")) {
                l->protocol = LINK_PROTO_DLT645;
            } else if (str_icmp(name, "cjt188")) {
                l->protocol = LINK_PROTO_CJT188;
            } else {
                l->protocol = LINK_PROTO_NONE;
            }
        } else {
            int32_t n;

            if (var_to_int32(pv, &n)) {
                l->protocol = (int8_t)n;
            }
        }
    }
    l->uart = (uint8_t)v_obj_num(obj, "uart", (double)l->uart);
    l->baudrate = (uint32_t)v_obj_num(obj, "baudrate",
                                      v_obj_num(obj, "baud",
                                                (double)l->baudrate));
    l->parity = link_parity_from(var_object_get(obj, "parity"));
    l->bits = (uint16_t)v_obj_num(obj, "bits",
                                  v_obj_num(obj, "data_bits", (double)l->bits));
    l->stop_bits = (uint16_t)v_obj_num(obj, "stop_bits",
                                       v_obj_num(obj, "stop",
                                                 (double)l->stop_bits));
    l->timeout_ms = (uint16_t)v_obj_num(obj, "timeout_ms",
                                        (double)l->timeout_ms);
}

static void device_from_var(const var_t *obj, device_t *d)
{
    const char *s;
    const var_t *addr;

    device_t_defaults(d);
    s = v_obj_str(obj, "id");
    if (s != NULL) {
        str_copy(d->id, sizeof(d->id), s);
    }
    s = v_obj_str(obj, "link_id");
    if (s != NULL) {
        str_copy(d->link_id, sizeof(d->link_id), s);
    }
    s = v_obj_str(obj, "platform_id");
    if (s != NULL) {
        str_copy(d->platform_id, sizeof(d->platform_id), s);
    }
    s = v_obj_str(obj, "product_id");
    if (s != NULL) {
        str_copy(d->product_id, sizeof(d->product_id), s);
    }
    s = v_obj_str(obj, "extra");
    if (s != NULL) {
        str_copy(d->extra, sizeof(d->extra), s);
    }
    addr = var_object_get(obj, "address");
    if (addr != NULL && addr->type == VAR_STRING) {
        d->address = parse_addr(addr->value.s);
    } else {
        d->address = (uint16_t)v_obj_num(obj, "address", (double)d->address);
    }
    d->disabled = (v_obj_num(obj, "disabled", 0.0) != 0.0) ? 1U : 0U;
    d->interval = (uint16_t)v_obj_num(obj, "interval", (double)d->interval);
    if (d->interval < 100U) {
        d->interval = 100U;
    }
}
#endif /* FS_ENABLE */

/* ============================== 字节流 ============================== */

static void gw_streams_close(void)
{
    uint8_t i;

    for (i = 0U; i < s_uart_n; i++) {
        uart_stream_close(&s_uarts[i]);
    }
    s_uart_n = 0U;
}

static stream_t *gw_link_open(const link_t *l)
{
    hal_uart_config_t cfg;
    uint32_t timeout_ms = (l->timeout_ms != 0U) ? l->timeout_ms
                                                : GATEWAY_DEFAULT_TIMEOUT;

    if (s_uart_n >= GATEWAY_MAX_LINKS) {
        return NULL;
    }
    memset(&cfg, 0, sizeof(cfg));
    cfg.id = l->uart;
    cfg.baudrate = (l->baudrate != 0U) ? l->baudrate : 9600U;
    switch (l->bits) {
    case 7U:
        cfg.word_length = HAL_UART_WORD_7BIT;
        break;
    case 9U:
        cfg.word_length = HAL_UART_WORD_9BIT;
        break;
    default:
        cfg.word_length = HAL_UART_WORD_8BIT;
        break;
    }
    cfg.parity = (l->parity == LINK_PARITY_EVEN)
                     ? HAL_UART_PARITY_EVEN
                     : ((l->parity == LINK_PARITY_ODD)
                            ? HAL_UART_PARITY_ODD
                            : HAL_UART_PARITY_NONE);
    cfg.stop_bits = (l->stop_bits == 2U) ? HAL_UART_STOP_2 : HAL_UART_STOP_1;
    cfg.flow_control = HAL_UART_FLOW_NONE;
    cfg.mode = HAL_UART_MODE_TX_RX;
    if (uart_stream_open(&s_uarts[s_uart_n], &cfg, timeout_ms) != 0) {
        return NULL;
    }
    return &s_uarts[s_uart_n++].base;
}

/* 协议枚举 → 协议注册名（0/未知按 modbus，与历史配置兼容） */
static const char *link_proto_name(int8_t proto)
{
    switch (proto) {
    case LINK_PROTO_DLT645:
        return "dlt645";
    case LINK_PROTO_CJT188:
        return "cjt188";
    default:
        return "modbus";
    }
}

/* ============================== 主站创建 ============================== */

static int gw_masters_create(void)
{
    uint32_t i;

    for (i = 0U; i < vec_size(&s_links); i++) {
        const link_t *l = (const link_t *)vec_at(&s_links, i);
        const char *proto;
        stream_t *io;
        gateway_master_t *m;
        var_t opts;

        if (l == NULL || l->id[0] == '\0') {
            return GATEWAY_ERR_PARAM;
        }
        if (map_contains(&s_masters, l->id)) {
            return GATEWAY_ERR_PARAM;       /* link id 重复 */
        }
        io = gw_link_open(l);
        if (io == NULL) {
            return GATEWAY_ERR_BUS;
        }
        proto = link_proto_name(l->protocol);
        LOG_I("gw", "link %s: uart%u %ubps protocol=%s", l->id,
              (unsigned)l->uart, (unsigned)l->baudrate, proto);

        (void)var_init(&opts);
        (void)var_object_new(&opts);
        (void)var_object_put_uint32(&opts, "timeout_ms",
                                    (l->timeout_ms != 0U) ? l->timeout_ms
                                                          : GATEWAY_DEFAULT_TIMEOUT);
        m = gateway_master_create(io, proto, &opts);
        var_free(&opts);
        if (m == NULL) {
            return GATEWAY_ERR_LIMIT;
        }
        if (!map_put(&s_masters, l->id, m)) {
            gateway_master_destroy(m);
            return GATEWAY_ERR_LIMIT;
        }
    }
    return GATEWAY_OK;
}

/* ============================== 链路加载 ============================== */

int gateway_load_link_json(const char *dir)
{
#ifdef FS_ENABLE
    char path[GATEWAY_PATH_MAX];
    char *sb;
    var_t root;
    uint32_t i;
    int rc = GATEWAY_OK;

    if (dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    links_ensure();
    vec_clear(&s_links);

    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    (void)str_printf(path, sizeof(path), "%s/links.json", dir);
    (void)var_init(&root);
    if (!var_from_json_file(path, &root, sb, GATEWAY_JSON_MAX)) {
        rc = GATEWAY_ERR_IO;
    } else if (root.type != VAR_ARRAY) {
        rc = GATEWAY_ERR_JSON;
    } else {
        for (i = 0U; i < var_array_size(&root); i++) {
            link_t l;

            link_from_var(var_array_get(&root, i), &l);
            if (l.id[0] == '\0' || vec_push(&s_links, &l) != 0) {
                rc = GATEWAY_ERR_JSON;
                break;
            }
        }
    }
    var_free(&root);
    ros_mem_free(sb);
    return rc;
#else
    (void)dir;
    return GATEWAY_ERR_PARAM;
#endif
}

int gateway_load_link_config(void)
{
    gw_links_blob_t *blob;
    uint32_t len = 0U;
    uint16_t i;
    int rc = CONFIG_OK;

    links_ensure();
    vec_clear(&s_links);

    blob = (gw_links_blob_t *)ros_mem_malloc(sizeof(*blob));
    if (blob == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    memset(blob, 0, sizeof(*blob));
    rc = config_load_raw(GATEWAY_CFG_KEY_LINKS, blob, sizeof(*blob), &len);
    if (rc == CONFIG_OK && len == sizeof(*blob)) {
        for (i = 0U; i < blob->count && i < GATEWAY_MAX_LINKS; i++) {
            if (blob->items[i].id[0] == '\0') {
                continue;
            }
            if (vec_push(&s_links, &blob->items[i]) != 0) {
                ros_mem_free(blob);
                return GATEWAY_ERR_LIMIT;
            }
        }
    }
    ros_mem_free(blob);
    return GATEWAY_OK;
}

int gateway_load_link(void)
{
#ifdef FS_ENABLE
    return gateway_load_link_json(GATEWAY_DEFAULT_DIR);
#else
    return gateway_load_link_config();
#endif
}

/* ============================== 物模型加载 ============================== */

static void gw_models_free(void)
{
    uint32_t i;

    if (!s_models_ready) {
        return;
    }
    for (i = 0U; i < vec_size(&s_models); i++) {
        thing_model_t **pp = (thing_model_t **)vec_at(&s_models, i);

        if (pp != NULL && *pp != NULL) {
            STRUCT_FREE(thing_model_t, *pp);
            ros_mem_free(*pp);
        }
    }
    vec_clear(&s_models);
    thing_model_reset();
}

static int gw_model_register_new(thing_model_t *m)
{
    models_ensure();
    if (m == NULL || vec_size(&s_models) >= GATEWAY_MAX_DEVICES) {
        return GATEWAY_ERR_LIMIT;
    }
    if (thing_model_register(m) != 0 ||
        vec_push(&s_models, &m) != 0) {
        return GATEWAY_ERR_LIMIT;
    }
    return GATEWAY_OK;
}

#ifdef FS_ENABLE
static int gw_model_json_one(const device_t *dev, void *user)
{
    const char *dir = (const char *)user;
    char path[GATEWAY_PATH_MAX];
    thing_model_t *m;

    if (dev->product_id[0] == '\0' ||
        thing_model_find(dev->product_id) != NULL) {
        return GATEWAY_OK;
    }
    m = (thing_model_t *)ros_mem_calloc(1U, sizeof(*m));
    if (m == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    (void)str_printf(path, sizeof(path), "%s/%s.json", dir, dev->product_id);
    if (thing_model_from_json_file(m, dev->product_id, path) != 0) {
        ros_mem_free(m);
        return GATEWAY_OK;          /* 模型缺失：设备保留，暂不取值 */
    }
    if (gw_model_register_new(m) != GATEWAY_OK) {
        STRUCT_FREE(thing_model_t, m);
        ros_mem_free(m);
        return GATEWAY_ERR_LIMIT;
    }
    return GATEWAY_OK;
}
#endif

#ifdef FS_ENABLE
typedef int (*device_visit_fn)(const device_t *dev, void *user);

static int gw_devices_json_scan(const char *dir, device_visit_fn fn, void *user)
{
    char path[GATEWAY_PATH_MAX];
    char *sb;
    var_t root;
    uint32_t i;
    int rc = GATEWAY_OK;

    if (dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    (void)str_printf(path, sizeof(path), "%s/devices.json", dir);
    (void)var_init(&root);
    if (!var_from_json_file(path, &root, sb, GATEWAY_JSON_MAX)) {
        rc = GATEWAY_ERR_IO;
    } else if (root.type != VAR_ARRAY) {
        rc = GATEWAY_ERR_JSON;
    } else {
        for (i = 0U; i < var_array_size(&root); i++) {
            device_t dev;

            device_from_var(var_array_get(&root, i), &dev);
            if (dev.id[0] == '\0') {
                rc = GATEWAY_ERR_JSON;
                break;
            }
            rc = fn(&dev, user);
            if (rc != GATEWAY_OK) {
                break;
            }
        }
    }
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}
#endif

int gateway_load_model_json(const char *dir)
{
#ifdef FS_ENABLE
    return gw_devices_json_scan(dir, gw_model_json_one, (void *)dir);
#else
    (void)dir;
    return GATEWAY_ERR_PARAM;
#endif
}

static int gw_model_config_one(const device_t *dev, void *user)
{
    char key[32];
    char *json;
    thing_model_t *m;
    int rc;

    (void)user;
    if (dev->product_id[0] == '\0' ||
        thing_model_find(dev->product_id) != NULL) {
        return GATEWAY_OK;
    }
    (void)str_printf(key, sizeof(key), GATEWAY_CFG_KEY_MODEL,
                     dev->product_id);
    json = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (json == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    memset(json, 0, GATEWAY_JSON_MAX);
    rc = config_load_raw(key, json, GATEWAY_JSON_MAX, NULL);
    if (rc != CONFIG_OK || json[0] == '\0') {
        ros_mem_free(json);
        return GATEWAY_OK;          /* 无模型配置：设备保留 */
    }
    m = (thing_model_t *)ros_mem_calloc(1U, sizeof(*m));
    if (m == NULL) {
        ros_mem_free(json);
        return GATEWAY_ERR_LIMIT;
    }
    if (thing_model_from_json_text(m, dev->product_id, json) != 0) {
        ros_mem_free(json);
        ros_mem_free(m);
        return GATEWAY_OK;
    }
    ros_mem_free(json);
    if (gw_model_register_new(m) != GATEWAY_OK) {
        STRUCT_FREE(thing_model_t, m);
        ros_mem_free(m);
        return GATEWAY_ERR_LIMIT;
    }
    return GATEWAY_OK;
}

static int gw_devices_config_scan(int (*fn)(const device_t *dev, void *user),
                                  void *user)
{
    gw_devices_blob_t *blob;
    uint32_t len = 0U;
    uint16_t i;
    int rc = GATEWAY_OK;

    blob = (gw_devices_blob_t *)ros_mem_malloc(sizeof(*blob));
    if (blob == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    memset(blob, 0, sizeof(*blob));
    rc = config_load_raw(GATEWAY_CFG_KEY_DEVICES, blob, sizeof(*blob), &len);
    if (rc == CONFIG_OK && len == sizeof(*blob)) {
        rc = GATEWAY_OK;
        for (i = 0U; i < blob->count && i < GATEWAY_MAX_DEVICES; i++) {
            if (blob->items[i].id[0] == '\0') {
                continue;
            }
            rc = fn(&blob->items[i], user);
            if (rc != GATEWAY_OK) {
                break;
            }
        }
    } else {
        rc = GATEWAY_OK;
    }
    ros_mem_free(blob);
    return rc;
}

int gateway_load_model_config(void)
{
    return gw_devices_config_scan(gw_model_config_one, NULL);
}

int gateway_load_model(void)
{
#ifdef FS_ENABLE
    return gateway_load_model_json(GATEWAY_DEFAULT_DIR);
#else
    return gateway_load_model_config();
#endif
}

/* ============================== 设备加载 ============================== */

static int gw_device_attach_one(const device_t *dev, void *user)
{
    gateway_master_t *m;
    int rc;

    (void)user;
    if (gateway_device_find(dev->id) != NULL) {
        return GATEWAY_ERR_PARAM;       /* id 重复 */
    }
    m = gateway_master_find(dev->link_id);
    if (m == NULL) {
        m = gateway_master_at(0U);      /* 未指定链路：挂第一个主站 */
    }
    if (m == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    rc = gateway_master_attach(m, dev);
    return (rc == GATEWAY_OK) ? GATEWAY_OK : rc;
}

int gateway_load_devices_json(const char *dir)
{
#ifdef FS_ENABLE
    return gw_devices_json_scan(dir, gw_device_attach_one, NULL);
#else
    (void)dir;
    return GATEWAY_ERR_PARAM;
#endif
}

int gateway_load_devices_config(void)
{
    return gw_devices_config_scan(gw_device_attach_one, NULL);
}

int gateway_load_devices(void)
{
#ifdef FS_ENABLE
    return gateway_load_devices_json(GATEWAY_DEFAULT_DIR);
#else
    return gateway_load_devices_config();
#endif
}

/* ============================== 生命周期 ============================== */

static void gw_runtime_reset(void)
{
    /* 主站销毁时会把设备从 s_devices 反注册 */
    gateway_master_reset();
    if (s_maps_ready) {
        map_clear(&s_masters);
        map_clear(&s_devices);
    }
    gw_streams_close();
    if (s_links_ready) {
        vec_clear(&s_links);
    }
    s_loaded = false;
}

int gateway_init(void)
{
    gw_runtime_reset();
    s_report_period_ms = GATEWAY_DEFAULT_REPORT;
    s_report_max_points = GATEWAY_REPORT_MAX_POINTS;
    maps_ensure();
    links_ensure();
    models_ensure();
    s_inited = true;

    gateway_uplink_attach();
    return GATEWAY_OK;
}

/* 加载链路/物模型/设备（不做停止与初始化，供任务上下文调用） */
static int gw_load_all(void)
{
    int rc;

    gw_runtime_reset();
    gw_models_free();

    rc = gateway_load_link();
    if (rc != GATEWAY_OK) {
        LOG_E("gw", "load links failed (%d)", rc);
        return rc;
    }
    rc = gw_masters_create();
    if (rc != GATEWAY_OK) {
        LOG_E("gw", "create masters failed (%d)", rc);
        return rc;
    }
    rc = gateway_load_model();
    if (rc != GATEWAY_OK) {
        LOG_E("gw", "load models failed (%d)", rc);
        return rc;
    }
    rc = gateway_load_devices();
    if (rc != GATEWAY_OK) {
        LOG_E("gw", "load devices failed (%d)", rc);
        return rc;
    }
    s_loaded = true;
    LOG_I("gw", "loaded: masters=%u devices=%u models=%u",
          (unsigned)gateway_master_count(), (unsigned)gateway_device_count(),
          (unsigned)thing_model_count());
    return GATEWAY_OK;
}

int gateway_load(void)
{
    if (!s_inited) {
        (void)gateway_init();
    }
    gateway_stop();
    return gw_load_all();
}

void gateway_unload(void)
{
    gateway_stop();
    gw_runtime_reset();
    gw_models_free();
}

/* ============================== 索引查询 ============================== */

gateway_master_t *gateway_master_find(const char *link_id)
{
    if (!s_maps_ready || link_id == NULL || link_id[0] == '\0') {
        return NULL;
    }
    return (gateway_master_t *)map_get_ptr(&s_masters, link_id);
}

gateway_dev_t *gateway_device_find(const char *id)
{
    if (!s_maps_ready || id == NULL || id[0] == '\0') {
        return NULL;
    }
    return (gateway_dev_t *)map_get_ptr(&s_devices, id);
}

uint32_t gateway_device_count(void)
{
    return s_maps_ready ? map_size(&s_devices) : 0U;
}

int gateway_device_register(gateway_dev_t *dev)
{
    if (dev == NULL || dev->base.id[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    maps_ensure();
    if (map_contains(&s_devices, dev->base.id)) {
        return GATEWAY_ERR_PARAM;
    }
    return map_put(&s_devices, dev->base.id, dev) ? GATEWAY_OK
                                                  : GATEWAY_ERR_LIMIT;
}

void gateway_device_unregister(const char *id)
{
    if (!s_maps_ready || id == NULL || id[0] == '\0') {
        return;
    }
    (void)map_remove(&s_devices, id);
}

/* ============================== 采集任务 ============================== */

static bool poll_due_devices(void)
{
    uint32_t now = ros_tick_get();
    uint32_t i;
    bool any = false;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

            if (d == NULL || d->base.disabled) {
                continue;
            }
            if ((int32_t)(now - d->next_due) >= 0) {
                (void)gateway_master_poll(m, d->base.id);
                any = true;
            }
        }
    }
    return any;
}

static void gateway_task_entry(void *arg)
{
    int rc = GATEWAY_OK;

    (void)arg;

    /* 初始化与加载放在任务上下文执行：
     * 主站/物模型/设备的内存都记到 gateway 任务名下。 */
    if (!s_inited) {
        (void)gateway_init();
    }
    if (!s_loaded) {
        rc = gw_load_all();
    }
    s_start_result = rc;
    s_start_done = true;
    if (rc != GATEWAY_OK) {
        s_task = NULL;
        ros_task_exit();
    }

    s_report_at = ros_tick_get() + gateway_report_period_ms();
    LOG_I("gw", "collect task started (report=%ums)",
          (unsigned)gateway_report_period_ms());

    while (!s_stop) {
        if (!poll_due_devices()) {
            ros_sleep_ms(10U);
        }
        if ((int32_t)(ros_tick_get() - s_report_at) >= 0) {
            s_report_at = ros_tick_get() + gateway_report_period_ms();
            (void)gateway_uplink_report(false);
        }
    }
    s_task = NULL;
    ros_task_exit();
}

int gateway_start(void)
{
    if (s_task != NULL) {
        return GATEWAY_OK;
    }

    s_stop = false;
    s_start_done = false;
    s_start_result = GATEWAY_OK;
    s_task = ros_task_create_dynamic("gateway", 6U, gateway_task_entry, NULL,
                                     4096U);
    if (s_task == NULL) {
        LOG_E("gw", "collect task create failed");
        return GATEWAY_ERR_IO;
    }

    /* 等待任务完成初始化与加载（资源记在 gateway 任务名下） */
    while (!s_start_done) {
        if (s_task == NULL) {
            return GATEWAY_ERR_IO;
        }
        ros_sleep_ms(1U);
    }
    return s_start_result;
}

void gateway_stop(void)
{
    int i;

    if (s_task == NULL) {
        return;
    }
    LOG_I("gw", "collect task stopping");
    s_stop = true;
    for (i = 0; i < 50 && s_task != NULL; i++) {
        ros_sleep_ms(10U);
    }
}

/* ============================== 便捷封装 ============================== */

int gateway_poll_once(const char *dev_id)
{
    uint32_t i;
    int ok = 0;

    if (gateway_master_count() == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    if (dev_id != NULL) {
        gateway_dev_t *dev = gateway_device_find(dev_id);

        if (dev == NULL) {
            return GATEWAY_ERR_NODEV;
        }
        (void)gateway_dev_poll(dev);
        return dev->online ? 1 : 0;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m != NULL) {
            (void)gateway_master_poll_all(m);
        }
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

            if (d != NULL && d->online) {
                ok++;
            }
        }
    }
    return ok;
}

int gateway_report(bool force)
{
    return gateway_uplink_report(force);
}

void gateway_mark_dirty(const char *dev_id, bool force)
{
    map_iter_t it;
    map_item_t item;

    if (!s_maps_ready) {
        return;
    }
    map_iter_begin(&s_devices, &it);
    while (map_iter_next(&it, &item)) {
        gateway_dev_t *dev = (gateway_dev_t *)item.value;
        map_iter_t vit;
        map_item_t val_item;

        if (dev == NULL) {
            continue;
        }
        if (dev_id != NULL && strcmp(dev->base.id, dev_id) != 0) {
            continue;
        }
        map_iter_begin(&dev->values, &vit);
        while (map_iter_next(&vit, &val_item)) {
            value_t *val = (value_t *)val_item.value;

            if (val == NULL) {
                continue;
            }
            if (force || val->qual == VALUE_Q_GOOD) {
                val->dirty = true;
            }
        }
    }
}

const gateway_dev_t *gateway_find_dev(const char *id)
{
    return gateway_device_find(id);
}

uint8_t gateway_online_count(void)
{
    map_iter_t it;
    map_item_t item;
    uint8_t n = 0U;

    if (!s_maps_ready) {
        return 0U;
    }
    map_iter_begin(&s_devices, &it);
    while (map_iter_next(&it, &item)) {
        const gateway_dev_t *d = (const gateway_dev_t *)item.value;

        if (d != NULL && d->online) {
            n++;
        }
    }
    return n;
}

int gateway_status(char *buf, uint32_t cap)
{
    int n;
    uint32_t i;

    if (buf == NULL || cap == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    n = str_printf(buf, cap,
                   "gateway: dir=%s masters=%u models=%u devices=%u online=%u\n",
                   GATEWAY_DEFAULT_DIR, (unsigned)gateway_master_count(),
                   (unsigned)thing_model_count(),
                   (unsigned)gateway_device_count(),
                   (unsigned)gateway_online_count());
    if (n < 0) {
        return n;
    }
    for (i = 0U; i < gateway_master_count() && (uint32_t)n < cap; i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;
        int x;

        if (m == NULL) {
            continue;
        }
        x = str_printf(buf + n, cap - (uint32_t)n,
                       "  [m%u] %s devs=%u polls=%u err=%u\n",
                       (unsigned)i,
                       (m->proto != NULL) ? m->proto->name : "?",
                       (unsigned)vec_size(&m->devs), (unsigned)m->polls,
                       (unsigned)m->errors);
        if (x < 0) {
            break;
        }
        n += x;
        for (k = 0U; k < vec_size(&m->devs) && (uint32_t)n < cap; k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            const gateway_dev_t *d = (pp != NULL) ? *pp : NULL;
            int y;

            if (d == NULL) {
                continue;
            }
            y = str_printf(buf + n, cap - (uint32_t)n,
                           "       %-12s product=%-12s addr=%u values=%u "
                           "polls=%u err=%u %s\n",
                           d->base.id, d->base.product_id,
                           (unsigned)d->base.address,
                           (unsigned)d->value_count, (unsigned)d->polls,
                           (unsigned)d->errors,
                           d->online ? "online" : "offline");
            if (y < 0) {
                break;
            }
            n += y;
        }
    }
    return n;
}

/* ============================== 运行参数 ============================== */

uint32_t gateway_report_period_ms(void)
{
    return s_report_period_ms;
}

void gateway_set_report_period(uint32_t ms)
{
    if (ms >= 1000U) {
        s_report_period_ms = ms;
    }
}

uint8_t gateway_report_max_points(void)
{
    return s_report_max_points;
}

void gateway_set_report_max_points(uint8_t n)
{
    if (n > 0U && n <= 100U) {
        s_report_max_points = n;
    }
}

bool gateway_loaded(void)
{
    return s_loaded;
}
