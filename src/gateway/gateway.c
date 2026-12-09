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

/*
 * 惰性初始化运行期索引 s_masters / s_devices。
 * 幂等：重复调用安全；map_init 失败不重试，但 s_maps_ready 仍置位，
 * 后续查询按空表处理（返回 0/NULL），不会崩溃。
 * 内存：map 节点由 ros_mem 分配，随 map_clear / 进程退出回收。
 * 并发：调用方需持有 gateway_lock（init/load 路径已持锁）。
 */
static void maps_ensure(void)
{
    if (!s_maps_ready) {
        (void)map_init(&s_masters);
        (void)map_init(&s_devices);
        s_maps_ready = true;
    }
}

/* ============================== 字节流 ============================== */

/*
 * 关闭并释放本模块打开的全部串口字节流。
 * 字节流位于静态池 s_uarts，地址稳定；主站只保存 stream_t*，不拥有它，
 * 因此必须在主站销毁之后再关闭（见 gw_runtime_reset 的调用顺序）。
 * 无返回值；s_uart_n 归零，重复调用安全。
 */
static void gw_streams_close(void)
{
    uint8_t i;

    for (i = 0U; i < s_uart_n; i++) {
        uart_stream_close(&s_uarts[i]);
    }
    s_uart_n = 0U;
}

/*
 * 按链路配置打开一个串口字节流。
 * 参数 l：链路配置（uart/baudrate/bits/parity/stop_bits/timeout_ms）。
 * 返回：指向静态池元素的 stream_t*（非堆内存，不需单独释放）；
 *       NULL 表示池已满（GATEWAY_MAX_LINKS）或打开失败。
 * 失败时不占用池槽位（s_uart_n 不递增），调用方按 GATEWAY_ERR_BUS 处理。
 * 缺省值：9600bps、8N1、无流控、超时 500ms，保证旧配置仍可工作。
 */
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
/*
 * 返回静态字符串常量，调用方不得释放；
 * 未知/0 回落 "modbus" 以兼容只配置了串口参数的老配置文件。
 */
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

/*
 * 为每条已解析链路创建主站并登记到 s_masters（link_id -> master）。
 * 参数：无，读取 gateway_load_link_count/at 的解析结果。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（link id 为空或重复）/
 *       GATEWAY_ERR_BUS（串口打开失败）/ GATEWAY_ERR_LIMIT（主站创建或登记失败）。
 * 内存：串口流由静态池 s_uarts 持有；主站堆分配后归 s_masters 所有，
 *       由 gateway_master_reset/destroy 释放（本函数不释放）。
 * 注意：中途失败不回滚已创建的主站，需由后续 gw_runtime_reset 统一清理；
 *       此时 s_loaded 仍为 false，不会对外表现为加载成功。
 * 并发：调用方持有 gateway_lock（并额外持有 master_lock）。
 */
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

/*
 * 释放全部运行期资源并清空索引（不释放物模型池）。
 * 顺序关键：先销毁主站（内部把设备从 s_devices 反注册），再清空两张 map，
 * 最后关闭串口流，避免主站仍引用已关闭的 stream。
 * 调用方必须持有 gateway_lock；gateway_load/unload 还额外持有 master_lock，
 * 以阻止 master 任务在释放期间回调旧设备。
 */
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

/*
 * 初始化网关单例：复位运行期状态、恢复默认上报参数、建立索引并挂接上行回调。
 * 返回：GATEWAY_OK（内部分配延迟到首次使用，初始化本身不失败）。
 * 并发：任意任务上下文可调用；重复调用等价于一次重置。
 * 注意：本函数不加载配置，需再调用 gateway_load()/gateway_start()；
 *       也会覆盖运行期通过命令修改过的上报周期。
 */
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
/*
 * 返回 GATEWAY_OK 或首个失败步骤的错误码；失败时 s_loaded 保持 false，
 * 已创建的部分主站/设备由下次 gw_runtime_reset 统一回收。
 * 前置：采集任务已停止且调用方已持有 master_lock（冻结下行回调）。
 * 本函数内部自行持有 gateway_lock。
 */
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

/*
 * 停止采集任务后重新加载链路、物模型与设备。
 * 返回：GATEWAY_OK / gateway_stop 的超时错误（此时不重载，避免与存活任务竞争）/
 *       加载阶段的错误码。
 * 数据流：配置文件 -> gateway_load_* 解析 -> 主站与设备索引重建。
 * 并发：先停任务，再持 master_lock 冻结 master 任务，确保没有回调访问旧设备。
 * 注意：首次调用会自动执行 gateway_init。
 */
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

/*
 * 停止采集任务并释放全部资源（含物模型池）。
 * 若任务在 GATEWAY_STOP_TIMEOUT_MS 内未退出，则记录错误并保持现状返回，
 * 绝不能释放：任务仍会访问主站/设备（use-after-free）。
 * 调用方无需持锁，本函数自行加锁。
 */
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

/*
 * 按链路 id 查主站；未初始化或参数非法返回 NULL。
 * 并发：内部持 gateway_lock，返回的指针在 load/unload 之间有效，
 *       调用方不得长期缓存。
 */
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

/*
 * 按设备 id 在全局索引 s_devices 中查找（map 查找，O(1)）。
 * 返回内部指针，非所有权转移；未就绪/参数非法返回 NULL。
 */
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

/* 返回已登记设备数；未初始化返回 0。 */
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

/*
 * 把设备指针登记到全局索引 s_devices（device_id -> dev）。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（空指针、空 id 或 id 重复）/
 *       GATEWAY_ERR_LIMIT（map 扩容失败）。
 * 所有权：只保存指针，不复制也不释放设备；设备由主站/dev 模块负责释放，
 *         因此卸载时必须先反注册再 free（见 gateway_master_detach）。
 * 并发：由 gateway_master_attach 在持锁路径调用，本函数自身不加锁。
 */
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

/* 从全局索引移除设备 id（只删索引，不释放设备内存）；参数非法时静默返回。 */
void gateway_device_unregister(const char *id)
{
    if (!s_maps_ready || id == NULL || id[0] == '\0') {
        return;
    }
    (void)map_remove(&s_devices, id);
}

/* ============================== 采集任务 ============================== */

/*
 * 扫描所有主站下的设备，对到达 next_due 的设备执行一次轮询。
 * 返回：true 表示本轮至少轮询了一台设备（调用方据此决定是否让出 CPU）。
 * 数据流：s_masters -> master->devs -> gateway_master_poll_dev。
 * 并发：采集任务上下文调用；已持有设备指针，故不再按 id 线性查找。
 * 边界：循环内外都检查 s_stop，尽量缩短停止等待；
 *       用 (int32_t)(now - next_due) >= 0 比较，容忍 tick 回绕。
 */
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

/*
 * 采集任务主体：初始化/加载 -> 周期轮询 -> 周期上报，直到 s_stop 置位。
 * 参数 arg 未使用。
 * 同步：加载结束后写 s_start_result/s_start_done，gateway_start 忙等该标志；
 *       加载失败时置 s_task=NULL 并退出任务（不进入轮询循环）。
 * 内存：主站/物模型/设备均在本任务上下文分配（归属 gateway 任务），
 *       生命周期由 load/unload 路径显式管理，不依赖任务栈。
 * 并发：s_stop 为 volatile，由 gateway_stop 置位；轮询/上报接口内部自行加锁。
 * 边界：轮询无事可做时 sleep 10ms，避免空转占满 CPU。
 */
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

/*
 * 创建采集任务并等待其完成初始化/加载。
 * 返回：GATEWAY_OK / GATEWAY_ERR_IO（任务创建失败或任务提前退出）/
 *       加载过程中的错误码（透传 s_start_result）。
 * 幂等：任务已在运行时直接返回 OK。
 * 并发：调用方处于其它任务上下文；以 1ms 为步长忙等 s_start_done，
 *       故本调用会阻塞至加载完成（解析物模型可能耗时较久）。
 * 栈：任务栈固定 8192 字节（见 ros_task_create_dynamic 第 5 参数），
 *       调小前需评估加载阶段的局部缓冲占用。
 */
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

/*
 * 停止采集任务：置 s_stop 后以 10ms 步进等待任务自行退出。
 * 返回：GATEWAY_OK / GATEWAY_ERR_IO（超过 GATEWAY_STOP_TIMEOUT_MS 仍未退出）。
 * 注意：超时返回错误时任务仍在运行，调用方不得释放其资源
 *       （gateway_unload 正是据此放弃释放）。
 */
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

/*
 * 立即采集一次（内部版本，调用方已持有 gateway_lock）。
 * dev_id != NULL：只轮询指定设备，返回 1=在线 / 0=离线 / 负错误码。
 * dev_id == NULL：轮询所有主站的全部设备，返回在线设备数。
 * 返回 GATEWAY_ERR_PARAM：无主站；GATEWAY_ERR_NODEV：设备不存在。
 * 注意：0 与正数是有效的“成功”结果，调用方不要把非负值当错误。
 */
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

/* gateway_poll_once_impl 的加锁封装。 */
int gateway_poll_once(const char *dev_id)
{
    int rc;

    gateway_lock();
    rc = gateway_poll_once_impl(dev_id);
    gateway_unlock();
    return rc;
}

/*
 * 立即上行一次；force=true 时忽略 dirty 标志、上报全部有效值。
 * 返回已上报设备数，负数为错误码（语义见 gateway_uplink_report）。
 */
int gateway_report(bool force)
{
    return gateway_uplink_report(force);
}

/*
 * 把匹配设备的有效值标记为 dirty，触发下一次上报。
 * dev_id 为 NULL 时遍历全部设备；force=true 时连非 GOOD 值也置 dirty，
 * 但上报侧仍按 qual==GOOD 过滤，故不会发送无效值。
 * 并发：持 gateway_lock；遍历 map 期间不得增删节点。
 */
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

/* gateway_device_find 的只读别名，返回 const 指针。 */
const gateway_dev_t *gateway_find_dev(const char *id)
{
    return gateway_device_find(id);
}

/*
 * 统计在线设备数（类型 uint8_t，超过 255 会回绕）。
 * 实际规模受 GATEWAY_MAX_DEVICES 约束，正常配置不会溢出。
 */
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

/*
 * 生成多行状态文本到 buf（调用方已持锁）。
 * 返回写入字节数（不含结尾 NUL，str_printf 语义）；负值表示参数非法或缓冲区不足。
 * 内容：汇总行（主站/模型/设备/在线数）+ 每个主站一行 + 每台设备一行。
 * 边界：每轮拼接前判断 n < cap，str_printf 返回负值即停止，
 *       保证不会写出 buf 之外。
 */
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

/* gateway_status_impl 的加锁封装：返回写入长度或负错误码。 */
int gateway_status(char *buf, uint32_t cap)
{
    int n;

    gateway_lock();
    n = gateway_status_impl(buf, cap);
    gateway_unlock();
    return n;
}

/* ============================== 运行参数 ============================== */

/* 返回当前上报周期（毫秒）。 */
uint32_t gateway_report_period_ms(void)
{
    return s_report_period_ms;
}

/* 设置上报周期；小于 1000ms 的输入被忽略，防止下行配置造成上报风暴。 */
void gateway_set_report_period(uint32_t ms)
{
    if (ms >= 1000U) {
        s_report_period_ms = ms;
    }
}

/* 返回单帧最大上报点数。 */
uint8_t gateway_report_max_points(void)
{
    return s_report_max_points;
}

/* 设置单帧最大点数；仅接受 1..100，其它值静默忽略（保持既有约束）。 */
void gateway_set_report_max_points(uint8_t n)
{
    if (n > 0U && n <= 100U) {
        s_report_max_points = n;
    }
}

/* 返回是否已完成过一次成功加载（s_loaded）；load 失败时为 false。 */
bool gateway_loaded(void)
{
    return s_loaded;
}
