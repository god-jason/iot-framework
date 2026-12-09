/*
 * gateway_master.c - 主站管理（协议实例 + 设备集合）
 */

#include "gateway_master.h"
#include "gateway_dev.h"
#include "gateway.h"

#include "ros.h"
#include "ros_task.h"
#include "ros_sched.h"
#include "ros_mutex.h"
#include "ros_port.h"
#include "ros_wait.h"
#include "modbus_decode.h"
#include "log.h"

#include <string.h>

#define GW_TAG "gw"

static vec_t s_masters;                   /* gateway_master_t* */
static bool  s_ready;

/* 网关总线/设备表串行锁（同任务可重入） */
static ros_mutex_t s_gw_mutex;
static ros_task_t *s_gw_owner;
static uint32_t    s_gw_depth;
static bool        s_gw_lock_ready;

/*
 * 获取网关串行锁（同一任务可重入，用 owner + depth 计数实现）。
 * 为什么可重入：轮询/上报接口会嵌套调用（如 poll -> read -> update），
 *               非重入互斥量会导致同任务自死锁。
 * ISR/无任务上下文：ros_current_task 为空时直接返回（不加锁），
 *                   因此 ISR 中不得调用会修改主站/设备结构的接口。
 * 互斥量在首次调用时于临界区内懒初始化，失败则静默降级（不加锁）。
 * 注意：加锁失败不返回状态，调用方无法感知；只在单任务环境下安全。
 */
void gateway_lock(void)
{
    ros_task_t *cur = ros_current_task;

    if (cur == NULL) {
        return;
    }
    if (s_gw_owner == cur) {
        s_gw_depth++;
        return;
    }
    if (!s_gw_lock_ready) {
        ros_port_critical_enter();
        if (!s_gw_lock_ready && ros_mutex_init(&s_gw_mutex) == ROS_OK) {
            s_gw_lock_ready = true;
        }
        ros_port_critical_exit();
    }
    if (!s_gw_lock_ready) {
        return;
    }
    (void)ros_mutex_lock(&s_gw_mutex, ROS_TIMEOUT_FOREVER);
    s_gw_owner = cur;
    s_gw_depth = 1U;
}

/*
 * 释放网关锁：仅锁持有者可解锁；深度未归零时只递减。
 * 与 gateway_lock 成对出现；内部 *_locked 版本的调用约定要求
 * 任何提前 return 路径都已保证解锁。
 */
void gateway_unlock(void)
{
    if (s_gw_owner == NULL || s_gw_owner != ros_current_task) {
        return;
    }
    if (s_gw_depth > 1U) {
        s_gw_depth--;
        return;
    }
    s_gw_depth = 0U;
    s_gw_owner = NULL;
    (void)ros_mutex_unlock(&s_gw_mutex);
}

/* ============================== 采集日志 ============================== */

/* 值转毫单位整数（避免 %f：newlib-nano 下不可用） */
/*
 * 浮点转千分之一整数（四舍五入），用于定点日志输出。
 * 为什么：newlib-nano 下 %f 不可用，统一用 long 打印 "整数.三位小数"。
 * 注意：先转 double 再放大，避免 float 在 -0.5 等边界上的舍入偏差。
 */
static long gw_float_milli(float f)
{
    double scaled = (double)f * 1000.0;

    return (long)((scaled >= 0.0) ? (scaled + 0.5) : (scaled - 0.5));
}

/*
 * 把 var_t 数值转为千分之一整数（INT32 乘 1000，FLOAT32 四舍五入）。
 * 非数值类型或空指针返回 0（日志场景，不报错）。
 */
static long gw_value_milli(const value_t *v)
{
    if (v == NULL) {
        return 0;
    }
    if (v->value.type == VAR_INT32) {
        return (long)v->value.value.i32 * 1000L;
    }
    if (v->value.type == VAR_FLOAT32) {
        return gw_float_milli(v->value.value.f32);
    }
    return 0;
}

/* 采集结果明细：每个属性一行（DEBUG 级；INFO 级保留设备汇总） */
/*
 * 仅在日志等级允许 INFO 及以上时遍历，避免生产环境做无谓的浮点换算；
 * 设备汇总行由调用方（poll_device）打印，这里不重复输出。
 */
static void gw_log_values(const gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL || g_log_level > LOG_LEVEL_INFO) {
        return;                         /* 等级已关闭：跳过遍历与浮点换算 */
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        const value_t *v = (const value_t *)item.value;
        long m;

        if (v == NULL) {
            continue;
        }
        m = gw_value_milli(v);
        LOG_INFO(GW_TAG, "  %s.%s=%ld.%03ld q=%u%s", dev->base.id, item.key,
              m / 1000L, (m < 0 ? -m : m) % 1000L, (unsigned)v->qual,
              v->dirty ? " *" : "");
    }
}

/* 懒初始化主站表（元素类型 gateway_master_t*），幂等；调用方需持锁。 */
static void masters_ensure(void)
{
    if (!s_ready) {
        (void)vec_init(&s_masters, (uint32_t)sizeof(gateway_master_t *), 2U);
        s_ready = true;
    }
}

/*
 * 取当前秒级时间戳：优先 RTC，未设置（返回 0）时回退到 tick/1000。
 * 为什么回退：无 RTC 的设备也需要给值表一个单调时间基准。
 */
static uint32_t now_sec(void)
{
    uint32_t t = ros_rtc_get_timestamp();

    if (t == 0U) {
        t = ros_tick_get() / 1000U;
    }
    return t;
}

/* ============================== 主站表 ============================== */

/* 返回主站数（内部加锁并确保表已初始化）。 */
uint32_t gateway_master_count(void)
{
    uint32_t n;

    gateway_lock();
    masters_ensure();
    n = vec_size(&s_masters);
    gateway_unlock();
    return n;
}

/*
 * 返回第 index 个主站指针；越界返回 NULL。
 * 返回非拥有指针，主站销毁后即失效。
 */
gateway_master_t *gateway_master_at(uint32_t index)
{
    gateway_master_t **pp;

    gateway_lock();
    masters_ensure();
    pp = (gateway_master_t **)vec_at(&s_masters, index);
    gateway_unlock();
    return (pp != NULL) ? *pp : NULL;
}

/*
 * 创建主站：按名字查协议 -> protocol_create 建协议实例 ->
 * 分配主站并初始化设备 vec -> 登记到全局 s_masters。
 * 参数：io 字节流（可为 NULL，由调用方持有并负责关闭）；
 *       protocol 协议注册名（如 "modbus"/"dlt645"/"cjt188"）；
 *       opts 协议私有配置（超时等），本函数不保留其引用。
 * 返回 NULL：协议不存在 / 协议实例创建失败 / 内存或 vec 分配失败 /
 *            登记失败（失败时已回滚协议实例与主站）。
 * 所有权：主站归 s_masters，由 gateway_master_destroy 释放；
 *         io 不归主站所有（协议实例只借用指针）。
 */
gateway_master_t *gateway_master_create(stream_t *io, const char *protocol,
                                        var_t *opts)
{
    const protocol_t *p;
    gateway_master_t *m;
    void *ctx;

    if (protocol == NULL) {
        return NULL;
    }
    p = protocol_find(protocol);
    if (p == NULL) {
        return NULL;
    }
    ctx = protocol_create(protocol, io, opts);
    if (ctx == NULL) {
        return NULL;
    }
    m = (gateway_master_t *)ros_mem_calloc(1U, sizeof(*m));
    if (m == NULL) {
        (void)protocol_destroy(p, ctx);
        return NULL;
    }
    m->proto = p;
    m->ctx = ctx;
    m->io = io;
    if (vec_init(&m->devs, (uint32_t)sizeof(gateway_dev_t *), 4U) != 0) {
        (void)protocol_destroy(p, ctx);
        ros_mem_free(m);
        return NULL;
    }
    masters_ensure();
    if (vec_push(&s_masters, &m) != 0) {
        vec_deinit(&m->devs);
        (void)protocol_destroy(p, ctx);
        ros_mem_free(m);
        return NULL;
    }
    return m;
}

/*
 * 销毁主站：释放全部设备（先反注册全局索引，再释放值表与结构体）->
 * 销毁协议实例 -> 从 s_masters 移除 -> 释放主站。
 * 顺序关键：先摘设备再销毁协议实例，避免释放过程中回调访问已释放 ctx。
 * 不关闭 io：字节流归应用/gateway 模块所有。
 * 边界：未登记的主站也能安全销毁（移除循环找不到即跳过）。
 */
void gateway_master_destroy(gateway_master_t *m)
{
    uint32_t i;

    if (m == NULL) {
        return;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);

        if (pp != NULL && *pp != NULL) {
            gateway_device_unregister((*pp)->base.id);
            gateway_dev_clear(*pp);
            ros_mem_free(*pp);
        }
    }
    vec_deinit(&m->devs);
    if (m->proto != NULL && m->ctx != NULL) {
        (void)protocol_destroy(m->proto, m->ctx);
    }
    masters_ensure();
    for (i = 0U; i < vec_size(&s_masters); i++) {
        gateway_master_t **pp = (gateway_master_t **)vec_at(&s_masters, i);

        if (pp != NULL && *pp == m) {
            (void)vec_remove(&s_masters, i, NULL);
            break;
        }
    }
    ros_mem_free(m);
}

/*
 * 销毁全部主站（每轮从尾部取一个）。
 * 尾删 + 重新读取 vec_size，避免删除过程中下标失效；
 * 空槽（NULL 指针）直接移除，保证循环必然收敛。
 */
void gateway_master_reset(void)
{
    uint32_t n;

    masters_ensure();
    while ((n = vec_size(&s_masters)) > 0U) {
        gateway_master_t *m = gateway_master_at(n - 1U);

        if (m != NULL) {
            gateway_master_destroy(m);
        } else {
            (void)vec_remove(&s_masters, n - 1U, NULL);
        }
    }
}

/* ============================== 设备挂载 ============================== */

/*
 * 把 device_t 配置挂载为主站下的设备。
 * 流程：参数/重复校验 -> 堆分配 gateway_dev_t -> 复制 base ->
 *       gateway_dev_init（建值表、绑定物模型）-> 加入 m->devs ->
 *       登记到全局 s_devices。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（参数非法或 id 重复）/
 *       GATEWAY_ERR_LIMIT（内存/vec 失败）/ gateway_dev_init 的错误码
 *       / 全局注册失败的错误码。
 * 所有权：设备结构体归 m->devs，同时被 s_devices 以 id 索引（同一指针）；
 *         释放必须走 detach/destroy 路径以同步两处。
 * 失败路径均已回滚（vec_remove + clear + free），不会留下半挂载设备。
 */
int gateway_master_attach(gateway_master_t *m, const device_t *cfg)
{
    gateway_dev_t *dev;
    int rc;

    if (m == NULL || cfg == NULL || cfg->id[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    if (gateway_dev_find(m, cfg->id) != NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = (gateway_dev_t *)ros_mem_calloc(1U, sizeof(*dev));
    if (dev == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    dev->base = *cfg;
    dev->master = m;
    rc = gateway_dev_init(dev, m);
    if (rc != GATEWAY_OK) {
        ros_mem_free(dev);
        return rc;
    }
    if (vec_push(&m->devs, &dev) != 0) {
        gateway_dev_clear(dev);
        ros_mem_free(dev);
        return GATEWAY_ERR_LIMIT;
    }
    /* 登记到 gateway 的全局设备表（s_devices） */
    rc = gateway_device_register(dev);
    if (rc != GATEWAY_OK) {
        (void)vec_remove(&m->devs, vec_size(&m->devs) - 1U, NULL);
        gateway_dev_clear(dev);
        ros_mem_free(dev);
        return rc;
    }
    return GATEWAY_OK;
}

/*
 * 按 id 卸载设备：先从全局索引移除，再释放值表与设备，最后从 vec 删除。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM / GATEWAY_ERR_NODEV（未找到）。
 * 顺序关键：先 unregister 再 free，避免其它任务通过索引拿到已释放内存。
 */
int gateway_master_detach(gateway_master_t *m, const char *dev_id)
{
    uint32_t i;

    if (m == NULL || dev_id == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);
        gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

        if (d != NULL && strcmp(d->base.id, dev_id) == 0) {
            gateway_device_unregister(d->base.id);
            gateway_dev_clear(d);
            ros_mem_free(d);
            (void)vec_remove(&m->devs, i, NULL);
            return GATEWAY_OK;
        }
    }
    return GATEWAY_ERR_NODEV;
}

/* ============================== 轮询 ============================== */

/*
 * 计算属性占用的寄存器/位数量（用于分配读取缓冲与校验长度）。
 * 线圈/离散输入按 1 位；寄存器按 format 换算（modbus_fmt_regs，
 * 如 float32=2 个寄存器），保证跨寄存器的 32/64 位值被完整读取。
 */
static uint16_t prop_span(const thing_property_t *p)
{
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        return 1U;
    }
    return modbus_fmt_regs((uint8_t)p->format);
}

/* 按 key 在物模型 properties 中线性查找属性定义；未找到返回 NULL。 */
static const thing_property_t *find_prop(const thing_model_t *model,
                                         const char *key)
{
    uint32_t i;

    if (model == NULL || key == NULL) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&model->properties); i++) {
        const thing_property_t *p =
            (const thing_property_t *)vec_at(&model->properties, i);

        if (p != NULL && strcmp(p->key, key) == 0) {
            return p;
        }
    }
    return NULL;
}

/*
 * 对单台设备执行一轮采集（调用方已持有 gateway_lock）。
 * 流程：逐个 poller -> protocol_read 读取一批寄存器/位 ->
 *       按 poller 下标把结果分发给该 poller 下的属性 -> 解码并写入值表。
 * 数据布局：
 *   regs[] : 保持/输入寄存器，每个元素 16 位，长度 p->len（寄存器个数）；
 *   bits[] : 线圈/离散输入，按位打包（LSB 优先），长度 ceil(p->len/8) 字节；
 *   字节序/端序（如 little_endian）由 modbus_property_decode 按属性 format 处理，
 *   本函数只搬运原始 16 位字。
 * 失败处理：读失败 -> 主站/设备错误计数 + 该 poller 下所有属性置 BAD；
 *           解码失败 / 超出 min..max -> 仅该属性置 BAD（越界时先写值再置 BAD，
 *           便于上层看到原始读数）。
 * 在线判定：本设备所有 poller 都失败才判定离线，并把全部值置 BAD。
 * 退避：离线后周期 = interval << min(fail,4)，上限 interval*16，
 *       避免故障设备长期占用总线。
 * 调度：函数末尾统一设置 next_due（在线用 base.interval）。
 * 边界：pollers 为空时 any_ok 保持 false，设备会被误判离线——
 *       因此物模型必须至少包含一个 poller。
 */
static void poll_device(gateway_master_t *m, gateway_dev_t *dev)
{
    const vec_t *pollers;
    uint32_t ts = now_sec();
    uint32_t i;
    bool any_ok = false;
    uint32_t period = 0U;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint8_t bits[(GATEWAY_MAX_REGS + 7U) / 8U];

    if (m == NULL || dev == NULL || dev->base.disabled || dev->model == NULL) {
        return;
    }
    dev->polls++;

    pollers = &dev->model->pollers;

    for (i = 0U; i < vec_size(pollers); i++) {
        const thing_poller_t *p =
            (const thing_poller_t *)vec_at(pollers, i);
        uint16_t out_len = 0U;
        uint32_t k;
        int rc;

        if (p == NULL) {
            continue;
        }
        memset(regs, 0, sizeof(regs));
        memset(bits, 0, sizeof(bits));
        rc = protocol_read(m->proto, m->ctx, p->addr, p->reg, p->len,
                           (p->reg == THING_REG_HOLDING ||
                            p->reg == THING_REG_INPUT) ? (void *)regs
                                                       : (void *)bits,
                           &out_len);
        if (rc != PROTOCOL_OK) {
            m->errors++;
            dev->errors++;
            LOG_WARN(GW_TAG, "%s poller %u read failed rc=%d", dev->base.id,
                  (unsigned)i, rc);
            for (k = 0U; k < vec_size(&dev->model->properties); k++) {
                const thing_property_t *pr =
                    (const thing_property_t *)vec_at(&dev->model->properties, k);

                if (pr != NULL && pr->poller == i) {
                    gateway_dev_value_set_bad(dev, pr);
                }
            }
            continue;
        }
        any_ok = true;

        for (k = 0U; k < vec_size(&dev->model->properties); k++) {
            const thing_property_t *pr =
                (const thing_property_t *)vec_at(&dev->model->properties, k);
            float v;

            if (pr == NULL || pr->poller != i) {
                continue;
            }
            if (modbus_property_decode(pr, p->addr, regs, p->len, bits, p->len,
                                       &v) != 0) {
                gateway_dev_value_set_bad(dev, pr);
                continue;
            }
            if (pr->min < pr->max && (v < pr->min || v > pr->max)) {
                gateway_dev_value_update(dev, pr, v, ts);
                gateway_dev_value_set_bad(dev, pr);
                continue;
            }
            gateway_dev_value_update(dev, pr, v, ts);
        }
    }

    if (!any_ok) {
        dev->fail++;
        gateway_dev_values_mark_bad(dev);
        dev->online = false;
        LOG_WARN(GW_TAG, "%s addr=%u offline (fail=%u errors=%u)",
              dev->base.id, (unsigned)dev->base.address,
              (unsigned)dev->fail, (unsigned)dev->errors);
        goto backoff;
    }
    dev->fail = 0U;
    dev->online = true;
    dev->last_ok = ros_tick_get();
    period = dev->base.interval;

    LOG_INFO(GW_TAG, "%s addr=%u online polls=%u errors=%u values=%u",
          dev->base.id, (unsigned)dev->base.address,
          (unsigned)dev->polls, (unsigned)dev->errors,
          (unsigned)dev->value_count);
    gw_log_values(dev);

backoff:
    if (!dev->online) {
        period = (uint32_t)dev->base.interval
                 << ((dev->fail > 4U) ? 4U : dev->fail);
        if (period > (uint32_t)dev->base.interval * 16U) {
            period = (uint32_t)dev->base.interval * 16U;
        }
    }
    dev->next_due = ros_tick_get() + period;
}

/*
 * 轮询入口：dev_id 为 NULL 等价于 poll_all；否则按 id 查找后轮询单台。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM / GATEWAY_ERR_NODEV。
 */
int gateway_master_poll(gateway_master_t *m, const char *dev_id)
{
    gateway_dev_t *dev;

    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (dev_id == NULL) {
        return gateway_master_poll_all(m);
    }
    gateway_lock();
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL) {
        gateway_unlock();
        return GATEWAY_ERR_NODEV;
    }
    poll_device(m, dev);
    gateway_unlock();
    return GATEWAY_OK;
}

/*
 * 按设备指针轮询（调用方已持有设备，免去按 id 查找）。
 * 返回 GATEWAY_OK / GATEWAY_ERR_PARAM；内部加锁，可与其它轮询接口混用。
 * 注意：dev 必须属于 m，否则会以错误的协议实例访问该设备。
 */
int gateway_master_poll_dev(gateway_master_t *m, struct gateway_device *dev)
{
    if (m == NULL || dev == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_lock();
    poll_device(m, dev);
    gateway_unlock();
    return GATEWAY_OK;
}

/*
 * 轮询主站下全部设备，主站级 polls 计数加一。
 * 单台设备失败不影响后续设备（错误在 poll_device 内部消化）。
 */
int gateway_master_poll_all(gateway_master_t *m)
{
    uint32_t i;

    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_lock();
    m->polls++;
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);

        if (pp != NULL && *pp != NULL) {
            poll_device(m, *pp);
        }
    }
    gateway_unlock();
    return GATEWAY_OK;
}

/* ============================== 单属性读写 ============================== */

/*
 * 单属性读取（调用方已持锁）：按物模型定位地址/类型 -> 总线读 ->
 * 解码 -> 更新值表 -> 可选地把缓存值拷出。
 * 参数：m 主站；dev_id/key 定位属性；value 可为 NULL（只刷新缓存）。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（参数非法或 span 越界）/
 *       GATEWAY_ERR_NODEV（设备/属性不存在）/ GATEWAY_ERR_IO（底层 IO）/
 *       GATEWAY_ERR_BUS（协议异常）/ GATEWAY_ERR_JSON（解码失败）。
 * 注意：value 为数值型 var_t 的值拷贝（标量），不涉及堆内存所有权。
 */
static int gateway_master_read_locked(gateway_master_t *m, const char *dev_id,
                                      const char *key, var_t *value)
{
    gateway_dev_t *dev;
    const thing_property_t *p;
    uint16_t span;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint8_t bits[(GATEWAY_MAX_REGS + 7U) / 8U];
    uint16_t out_len = 0U;
    float v = 0.0f;
    value_t *slot;
    int rc;

    if (m == NULL || dev_id == NULL || key == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL || dev->model == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    p = find_prop(dev->model, key);
    if (p == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    span = prop_span(p);
    if (span == 0U || span > GATEWAY_MAX_REGS) {
        return GATEWAY_ERR_PARAM;
    }
    memset(regs, 0, sizeof(regs));
    memset(bits, 0, sizeof(bits));
    rc = protocol_read(m->proto, m->ctx, p->address, (uint16_t)p->register_type,
                       span,
                       (p->register_type == THING_REG_HOLDING ||
                        p->register_type == THING_REG_INPUT) ? (void *)regs
                                                             : (void *)bits,
                       &out_len);
    if (rc != PROTOCOL_OK) {
        m->errors++;
        dev->errors++;
        return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
    }
    if (modbus_property_decode(p, p->address, regs, span, bits, span, &v) != 0) {
        return GATEWAY_ERR_JSON;
    }
    gateway_dev_value_update(dev, p, v, now_sec());
    slot = gateway_dev_value(dev, key);
    if (slot == NULL) {
        return GATEWAY_ERR_IO;
    }
    {
        long mv = gw_float_milli(v);

        LOG_DEBUG(GW_TAG, "%s.%s read=%ld.%03ld", dev->base.id, key,
              mv / 1000L, (mv < 0 ? -mv : mv) % 1000L);
    }
    if (value != NULL) {
        *value = slot->value;
    }
    return GATEWAY_OK;
}

/*
 * 单属性写入（调用方已持锁）：校验只写保持寄存器 -> 位属性先读回原寄存器
 * 做读改写（保留同寄存器内其它位）-> modbus_property_encode 编码 ->
 * 写总线 -> 成功后同步更新缓存。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（参数、类型、span 或编码失败）/
 *       GATEWAY_ERR_NODEV / GATEWAY_ERR_IO / GATEWAY_ERR_BUS。
 * 长度：len = span * 2（每寄存器 2 字节），线上字节序由协议层负责。
 * 注意：位写入必须读改写，否则会清掉同一寄存器内的其它控制位。
 */
static int gateway_master_write_locked(gateway_master_t *m, const char *dev_id,
                                       const char *key, const var_t *value)
{
    gateway_dev_t *dev;
    const thing_property_t *p;
    uint16_t span;
    uint16_t regs[GATEWAY_MAX_REGS];
    uint16_t len;
    float f = 0.0f;
    int rc;

    if (m == NULL || dev_id == NULL || key == NULL || value == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    dev = gateway_dev_find(m, dev_id);
    if (dev == NULL || dev->model == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    p = find_prop(dev->model, key);
    if (p == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    if (p->register_type != THING_REG_HOLDING) {
        return GATEWAY_ERR_PARAM;
    }
    if (value->type == VAR_INT32) {
        f = (float)value->value.i32;
    } else if (value->type == VAR_FLOAT32) {
        f = value->value.f32;
    } else {
        return GATEWAY_ERR_PARAM;
    }
    span = prop_span(p);
    if (span == 0U || span > GATEWAY_MAX_REGS) {
        return GATEWAY_ERR_PARAM;
    }
    memset(regs, 0, sizeof(regs));
    /* 位属性按读改写处理，保留同一寄存器中的其它位 */
    if (p->bit >= 1U) {
        uint16_t out_len = 0U;

        rc = protocol_read(m->proto, m->ctx, p->address, THING_REG_HOLDING,
                           span, regs, &out_len);
        if (rc != PROTOCOL_OK) {
            m->errors++;
            dev->errors++;
            return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
        }
    }
    if (modbus_property_encode(p, p->address, f, regs, span, NULL, 0U) != 0) {
        return GATEWAY_ERR_PARAM;
    }
    len = (uint16_t)(span * 2U);
    rc = protocol_write(m->proto, m->ctx, p->address, THING_REG_HOLDING,
                        regs, &len);
    if (rc != PROTOCOL_OK) {
        m->errors++;
        dev->errors++;
        return (rc < 0) ? GATEWAY_ERR_IO : GATEWAY_ERR_BUS;
    }
    gateway_dev_value_update(dev, p, f, now_sec());
    {
        long mv = gw_float_milli(f);

        LOG_INFO(GW_TAG, "%s.%s write=%ld.%03ld ok", dev->base.id, key,
              mv / 1000L, (mv < 0 ? -mv : mv) % 1000L);
    }
    return GATEWAY_OK;
}

/* 加锁封装 gateway_master_read_locked。 */
int gateway_master_read(gateway_master_t *m, const char *dev_id,
                        const char *key, var_t *value)
{
    int rc;

    gateway_lock();
    rc = gateway_master_read_locked(m, dev_id, key, value);
    gateway_unlock();
    return rc;
}

/* 加锁封装 gateway_master_write_locked。 */
int gateway_master_write(gateway_master_t *m, const char *dev_id,
                         const char *key, const var_t *value)
{
    int rc;

    gateway_lock();
    rc = gateway_master_write_locked(m, dev_id, key, value);
    gateway_unlock();
    return rc;
}
