/*
 * gateway_dev.c - 设备封装（实体 + 值表）
 */

#include "gateway_dev.h"
#include "common.h"
#include "gateway.h"

#include "ros.h"

#include <string.h>

/* ============================== 值表 ============================== */

/*
 * value_t 的释放回调（供 map/vec 使用）：先释放 var_t 内部资源，再释放结构体。
 * 注意：value_t 由 ros_mem_calloc 分配，必须与 ros_mem_free 配对，
 *       释放顺序不能颠倒（先 var_free 再 free 结构体）。
 */
static void value_free(void *p)
{
    if (p != NULL) {
        var_free(&((value_t *)p)->value);
        free(p);
    }
}

/*
 * 分配并初始化一个 value_t，质量置为 qual（通常是 VALUE_Q_NOT_INIT）。
 * 返回 NULL 表示堆分配失败；此时调用方无需清理。
 * 内存：结构体归调用方，最终由 value_free 释放。
 */
static value_t *value_new(uint8_t qual)
{
    value_t *v = (value_t *)calloc(1U, sizeof(value_t));

    if (v != NULL) {
        var_init(&v->value);
        v->qual = qual;
    }
    return v;
}

/* 按属性 key 查值表，未找到返回 NULL（不创建）；返回内部指针，非所有权转移。 */
value_t *gateway_dev_value(gateway_dev_t *dev, const char *key)
{
    if (dev == NULL || key == NULL) {
        return NULL;
    }
    return (value_t *)map_get_ptr(&dev->values, key);
}

/*
 * 查值表，不存在则创建（初始质量 NOT_INIT）并递增 value_count。
 * 返回 NULL：参数非法 / 分配失败 / 插入失败（临时对象已回收）。
 * 所有权：新节点归 dev->values，由 gateway_dev_clear 统一释放。
 * 并发：调用方需持有 gateway_lock（load/poll 路径已持有）。
 */
value_t *gateway_dev_value_ensure(gateway_dev_t *dev, const char *key)
{
    value_t *v;

    if (dev == NULL || key == NULL) {
        return NULL;
    }
    v = (value_t *)map_get_ptr(&dev->values, key);
    if (v != NULL) {
        return v;
    }
    v = value_new(VALUE_Q_NOT_INIT);
    if (v == NULL) {
        return NULL;
    }
    if (!map_put(&dev->values, key, v)) {
        value_free(v);
        return NULL;
    }
    dev->value_count++;
    return v;
}

/*
 * 比较缓存值与新值是否相等（按缓存实际存储类型：整数槽转 float 比较，浮点槽直接比较）。
 * 为什么直接比而非用容差：调用方已按精度量化，这里只需判断“数值是否变化”；
 * 整数槽的量化误差在写入前已通过四舍五入消除。
 */
static bool value_equals(const value_t *val, float v)
{
    switch (val->value.type) {
    case VAR_INT32:
        return ((float)val->value.value.i32 == v);
    case VAR_FLOAT32:
        return (val->value.value.f32 == v);
    default:
        return false;
    }
}

/*
 * 用一次成功采集的结果更新设备值表。
 * 参数：dev 目标设备；prop 属性定义（决定整数/浮点存储）；
 *       v 解码后的值；ts 采集时间（秒）。
 * 存储策略：F32/F64 或 precision>0 存浮点，否则四舍五入存 int32，
 *           使上报值与设备/物模型声明的精度一致。
 * dirty：质量从非 GOOD 变 GOOD、或数值发生变化时置位；qual 统一置 GOOD。
 * 注意：必须先算 changed 再写值，否则会拿新值与自身比较，导致永不置脏。
 */
void gateway_dev_value_update(gateway_dev_t *dev, const thing_property_t *prop,
                              float v, uint32_t ts)
{
    value_t *val;
    bool changed;
    bool is_float;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val == NULL) {
        return;
    }
    /* 浮点格式必须保留小数；其余按 precision 决定存整数还是浮点 */
    is_float = (prop->format == THING_FMT_F32 ||
                prop->format == THING_FMT_F64 ||
                prop->precision > 0U);
    if (!is_float) {
        int32_t iv = (int32_t)((v >= 0.0f) ? (v + 0.5f) : (v - 0.5f));

        changed = (val->qual != VALUE_Q_GOOD) || !value_equals(val, (float)iv);
        var_set_int32(&val->value, iv);
    } else {
        changed = (val->qual != VALUE_Q_GOOD) || !value_equals(val, v);
        var_set_float32(&val->value, v);
    }
    val->ts = ts;
    val->qual = VALUE_Q_GOOD;
    if (changed) {
        val->dirty = true;
    }
}

/* 把单个属性标记为 BAD（采集/解码失败时使用），不清除旧值与时间戳。 */
void gateway_dev_value_set_bad(gateway_dev_t *dev, const thing_property_t *prop)
{
    value_t *val;

    if (dev == NULL || prop == NULL) {
        return;
    }
    val = gateway_dev_value_ensure(dev, prop->key);
    if (val != NULL) {
        val->qual = VALUE_Q_BAD;
    }
}

/*
 * 把设备全部属性标记为 BAD（整台设备通讯失败时使用）。
 * 只改质量、保留缓存值，上报侧按 QUAL 过滤，避免发送失效数据。
 */
void gateway_dev_values_mark_bad(gateway_dev_t *dev)
{
    map_iter_t it;
    map_item_t item;

    if (dev == NULL) {
        return;
    }
    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item)) {
        if (item.value != NULL) {
            ((value_t *)item.value)->qual = VALUE_Q_BAD;
        }
    }
}

/* ============================== 设备 ============================== */

/*
 * 初始化设备运行期状态并预建值表。
 * 参数：dev 已填好 base（id/product_id/address 等）的设备；master 所属主站。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（空指针或空 id）/
 *       GATEWAY_ERR_LIMIT（值表初始化或预建属性失败）/
 *       GATEWAY_ERR_MODEL（物模型与协议不匹配）。
 * 缺物模型时返回 OK 但 model==NULL：设备可挂载、暂不采集，
 * 后续重新加载物模型后可恢复（见 gateway_load_model_*）。
 * 内存：值表节点归 dev->values；dev 本身由调用方（master_attach）分配并释放。
 * 注意：本函数面向"新建设备"（base 已填、其余字段清零），
 *       不要在已初始化的设备上重复调用，否则会重建值表。
 */
int gateway_dev_init(gateway_dev_t *dev, gateway_master_t *master)
{
    uint32_t i;

    if (dev == NULL || master == NULL || dev->base.id[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    dev->master = master;
    dev->online = false;
    dev->fail = 0U;
    dev->polls = 0U;
    dev->errors = 0U;
    dev->next_due = 0U;
    dev->last_ok = 0U;
    dev->value_count = 0U;
    if (map_init(&dev->values) != 0) {
        return GATEWAY_ERR_LIMIT;
    }
    dev->model = thing_model_find(dev->base.product_id);
    if (dev->model == NULL) {
        return GATEWAY_OK;              /* 允许暂时缺少物模型，后续重新加载 */
    }
    if (protocol_normalize(master->proto, dev->model) != PROTOCOL_OK) {
        return GATEWAY_ERR_MODEL;
    }
    for (i = 0U; i < vec_size(&dev->model->properties); i++) {
        const thing_property_t *pr =
            (const thing_property_t *)vec_at(&dev->model->properties, i);

        if (pr != NULL && gateway_dev_value_ensure(dev, pr->key) == NULL) {
            return GATEWAY_ERR_LIMIT;
        }
    }
    return GATEWAY_OK;
}

/*
 * 把设备配置列表挂到第 0 个主站（测试/单链路便捷入口）。
 * 参数 devices：vec_t<device_t>，元素按值复制到 gateway_dev_t.base。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（空列表或无主站）/ 挂载错误码。
 * 注意：只使用 gateway_master_at(0)，多链路场景应直接调用 gateway_master_attach。
 * 所有权：不接管 devices，调用方负责释放；设备实体由主站分配。
 */
int gateway_dev_load(vec_t *devices)
{
    gateway_master_t *m;
    uint32_t i;

    if (devices == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    m = gateway_master_at(0U);
    if (m == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(devices); i++) {
        const device_t *cfg = (const device_t *)vec_at(devices, i);
        int rc;

        if (cfg == NULL) {
            continue;
        }
        rc = gateway_master_attach(m, cfg);
        if (rc != GATEWAY_OK) {
            return rc;
        }
    }
    return GATEWAY_OK;
}

/* 在单个主站的设备集合中按 id 线性查找；未找到返回 NULL。 */
gateway_dev_t *gateway_dev_find(gateway_master_t *m, const char *id)
{
    uint32_t i;

    if (m == NULL || id == NULL) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&m->devs); i++) {
        gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, i);
        gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

        if (d != NULL && strcmp(d->base.id, id) == 0) {
            return d;
        }
    }
    return NULL;
}

/*
 * 跨主站按 id 查找设备（逐主站线性查找）。
 * 返回非拥有指针；与 gateway_device_find 的全局 map 索引不同，
 * 本函数不依赖 s_devices，适合测试或索引未建立时使用。
 */
gateway_dev_t *gateway_dev_find_global(const char *id)
{
    uint32_t i;

    if (id == NULL) {
        return NULL;
    }
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_dev_t *d = gateway_dev_find(gateway_master_at(i), id);

        if (d != NULL) {
            return d;
        }
    }
    return NULL;
}

/* 轮询单台设备（委托给所属主站，加锁由主站内部完成）。 */
int gateway_dev_poll(gateway_dev_t *dev)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_poll_dev(dev->master, dev);
}

/*
 * 读取单个属性：总线读 -> 解码并刷新值表 -> 成功时把缓存值写入 value。
 * 返回主站错误码；value 可为 NULL（仅刷新缓存）。
 * 数据流：master -> protocol_read -> 值表 -> 调用方。
 */
int gateway_dev_read(gateway_dev_t *dev, const char *key, var_t *value)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_read(dev->master, dev->base.id, key, value);
}

/*
 * 写单个属性：编码后写总线，成功后同步更新值表缓存。
 * 仅支持保持寄存器，其它寄存器类型返回 GATEWAY_ERR_PARAM。
 * 返回主站错误码；失败时缓存保持原值。
 */
int gateway_dev_write(gateway_dev_t *dev, const char *key, const var_t *value)
{
    if (dev == NULL || dev->master == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    return gateway_master_write(dev->master, dev->base.id, key, value);
}

/*
 * 释放设备值表并清空运行期指针（不释放 dev 本身，dev->base 保留）。
 * 调用后设备可重新 gateway_dev_init；必须在从主站/全局索引摘除之后调用。
 */
void gateway_dev_clear(gateway_dev_t *dev)
{
    if (dev == NULL) {
        return;
    }
    map_deinit(&dev->values);
    dev->model = NULL;
    dev->master = NULL;
    dev->value_count = 0U;
}

/* 统计在线设备数；返回类型 uint8_t，超过 255 会回绕（受设备上限约束）。 */
uint8_t gateway_dev_online_count(void)
{
    uint32_t i;
    uint32_t k;
    uint8_t n = 0U;

    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            const gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

            if (d != NULL && d->online) {
                n++;
            }
        }
    }
    return n;
}
