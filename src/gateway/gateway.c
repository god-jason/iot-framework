/*
 * gateway.c - 采集网关主入口
 *
 * 加载流程：
 *   1) gateway_load_link()     解析链路（JSON 或 fkv 配置）
 *   2) 每条链路创建字节流与主站（gateway_master_create）
 *   3) gateway_load_devices()  解析设备，逐个按 product_id 加载物模型，
 *                              再按 link_id 挂载到主站
 *
 * 全局索引：
 *   s_masters : link_id -> gateway_master_t*
 *   s_devices : device_id -> gateway_dev_t*
 */

#include "gateway.h"
#include "master.h"

#include "ros.h"
#include "strings.h"
#include "var.h"
#include "uart_stream.h"
#include "hal_uart.h"
#include "log.h"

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

/* 运行期索引 */
static map_t s_masters;               /* link_id -> gateway_master_t* */
static map_t s_devices;               /* device_id -> gateway_dev_t* */
static bool  s_maps_ready;

/* 字节流池（地址稳定，交给主站后由本模块关闭） */
static uart_stream_t s_uarts[GATEWAY_MAX_LINKS];
static uint8_t       s_uart_n;

/* ============================== 小工具 ============================== */

static void maps_ensure(void)
{
    if (!s_maps_ready) {
        (void)map_init(&s_masters);
        (void)map_init(&s_devices);
        s_maps_ready = true;
    }
}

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

    for (i = 0U; i < gateway_load_link_count(); i++) {
        const link_t *l = gateway_load_link_at(i);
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
        LOG_INFO("gw", "link %s: uart%u %ubps protocol=%s", l->id,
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

/* ============================== 生命周期 ============================== */

static void gw_runtime_reset(void)
{
    gateway_lock();
    /* 主站销毁时会把设备从 s_devices 反注册 */
    gateway_master_reset();
    if (s_maps_ready) {
        map_clear(&s_masters);
        map_clear(&s_devices);
    }
    gw_streams_close();
    gateway_load_reset();
    s_loaded = false;
    gateway_unlock();
}

int gateway_init(void)
{
    gateway_lock();
    gw_runtime_reset();
    s_report_period_ms = GATEWAY_DEFAULT_REPORT;
    s_report_max_points = GATEWAY_REPORT_MAX_POINTS;
    maps_ensure();
    s_inited = true;
    gateway_unlock();

    gateway_uplink_attach();
    return GATEWAY_OK;
}

/* 加载链路/物模型/设备（不做停止与初始化，供任务上下文调用） */
static int gw_load_all(void)
{
    int rc;

    gateway_lock();
    gw_runtime_reset();
    gateway_load_models_free();

    rc = gateway_load_link();
    if (rc != GATEWAY_OK) {
        LOG_ERROR("gw", "load links failed (%d)", rc);
        goto out;
    }
    rc = gw_masters_create();
    if (rc != GATEWAY_OK) {
        LOG_ERROR("gw", "create masters failed (%d)", rc);
        goto out;
    }
    rc = gateway_load_devices();
    if (rc != GATEWAY_OK) {
        LOG_ERROR("gw", "load devices failed (%d)", rc);
        goto out;
    }
    s_loaded = true;
    LOG_INFO("gw", "loaded: masters=%u devices=%u models=%u",
          (unsigned)gateway_master_count(), (unsigned)gateway_device_count(),
          (unsigned)thing_model_count());
out:
    gateway_unlock();
    return rc;
}

int gateway_load(void)
{
    int rc;

    if (!s_inited) {
        (void)gateway_init();
    }
    rc = gateway_stop();
    if (rc != GATEWAY_OK) {
        LOG_ERROR("gw", "stop timeout, skip reload");
        return rc;
    }
    /* 采集任务已退出；再冻结 master 任务，确保没有下行回调访问旧设备 */
    master_lock();
    rc = gw_load_all();
    master_unlock();
    return rc;
}

void gateway_unload(void)
{
    if (gateway_stop() != GATEWAY_OK) {
        LOG_ERROR("gw", "stop timeout, keep resources");
        return;                         /* 任务仍存活：禁止释放 */
    }
    master_lock();
    gw_runtime_reset();
    gateway_load_models_free();
    master_unlock();
}

/* ============================== 索引查询 ============================== */

gateway_master_t *gateway_master_find(const char *link_id)
{
    gateway_master_t *m;

    if (!s_maps_ready || link_id == NULL || link_id[0] == '\0') {
        return NULL;
    }
    gateway_lock();
    m = (gateway_master_t *)map_get_ptr(&s_masters, link_id);
    gateway_unlock();
    return m;
}

gateway_dev_t *gateway_device_find(const char *id)
{
    gateway_dev_t *dev;

    if (!s_maps_ready || id == NULL || id[0] == '\0') {
        return NULL;
    }
    gateway_lock();
    dev = (gateway_dev_t *)map_get_ptr(&s_devices, id);
    gateway_unlock();
    return dev;
}

uint32_t gateway_device_count(void)
{
    uint32_t n;

    if (!s_maps_ready) {
        return 0U;
    }
    gateway_lock();
    n = map_size(&s_devices);
    gateway_unlock();
    return n;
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
    uint32_t mcount = gateway_master_count();
    uint32_t i;
    bool any = false;

    for (i = 0U; i < mcount && !s_stop; i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

            if (s_stop) {
                break;                  /* 尽快响应 stop，缩短退出等待 */
            }
            if (d == NULL || d->base.disabled) {
                continue;
            }
            if ((int32_t)(now - d->next_due) >= 0) {
                /* 已持有设备指针，直接轮询，避免按 id 再次线性查找 */
                (void)gateway_master_poll_dev(m, d);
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
    LOG_INFO("gw", "collect task started (report=%ums)",
          (unsigned)gateway_report_period_ms());

    while (!s_stop) {
        if (!poll_due_devices()) {
            ros_sleep_ms(10U);
        }
        if (!s_stop && (int32_t)(ros_tick_get() - s_report_at) >= 0) {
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
                                     8192U);
    if (s_task == NULL) {
        LOG_ERROR("gw", "collect task create failed");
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

int gateway_stop(void)
{
    uint32_t waited = 0U;

    if (s_task == NULL) {
        return GATEWAY_OK;
    }
    LOG_INFO("gw", "collect task stopping");
    s_stop = true;
    while (s_task != NULL && waited < GATEWAY_STOP_TIMEOUT_MS) {
        ros_sleep_ms(10U);
        waited += 10U;
    }
    if (s_task != NULL) {
        LOG_ERROR("gw", "collect task stop timeout (%ums)", (unsigned)waited);
        return GATEWAY_ERR_IO;
    }
    return GATEWAY_OK;
}

/* ============================== 便捷封装 ============================== */

static int gateway_poll_once_impl(const char *dev_id)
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

int gateway_poll_once(const char *dev_id)
{
    int rc;

    gateway_lock();
    rc = gateway_poll_once_impl(dev_id);
    gateway_unlock();
    return rc;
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
    gateway_lock();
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
    gateway_unlock();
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
    gateway_lock();
    map_iter_begin(&s_devices, &it);
    while (map_iter_next(&it, &item)) {
        const gateway_dev_t *d = (const gateway_dev_t *)item.value;

        if (d != NULL && d->online) {
            n++;
        }
    }
    gateway_unlock();
    return n;
}

static int gateway_status_impl(char *buf, uint32_t cap)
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

int gateway_status(char *buf, uint32_t cap)
{
    int n;

    gateway_lock();
    n = gateway_status_impl(buf, cap);
    gateway_unlock();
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
