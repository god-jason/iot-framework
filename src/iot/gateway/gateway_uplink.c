/*
 * gateway_uplink.c - 平台上行（遍历主站/设备的值表）与下行
 */

#include "gateway_uplink.h"
#include "gateway_master.h"
#include "gateway.h"

#include "ros.h"
#include "common.h"
#include "master.h"
#include "var.h"
#include "var_json.h"
#include "string_stream.h"

#include <string.h>

/* ============================== 组包 ============================== */

/*
 * 生成上报消息 id："gw-" + tick(8 位十六进制) + 自增序号(4 位十六进制)，
 * 固定 15 字符 + NUL，输出受 cap 限制。
 * seq 为函数内静态变量，非线程安全：仅在上报路径（持锁或单任务）中使用。
 */
static void make_msg_id(char *buf, uint32_t cap)
{
    static uint32_t seq;

    (void)snprintf(buf, cap, "gw-%08x%04x", (unsigned)ros_tick_get(),
                     (unsigned)(seq++ & 0xFFFFU));
}

/* 组包：id + params + time（只构造 var_t，JSON 文本由调用方用 var_json 生成） */
/*
 * 参数：keys/vals 为并行数组（长度 count），vals 指向设备值表中的 value_t；
 *       root 为输出对象。
 * 返回：GATEWAY_OK / GATEWAY_ERR_PARAM（root 为空）/ GATEWAY_ERR_IO（分配或写入失败）。
 * 所有权：成功后 root 归调用方，需 var_free；失败路径内部已释放。
 * 注意：var_object_put_var 会深拷贝，故 params 写入 root 后仍需 var_free(&params)；
 *       time 为占位时间（tick + 固定基准 1700000000000），不是真实 Unix 时间。
 * 易错点：id 使用栈上缓冲，而 var_set_string 是借用语义，
 *         返回后若该栈帧被覆盖，序列化时 id 可能损坏。
 */
static int build_payload(const char *const *keys, value_t *const *vals,
                         uint16_t count, var_t *root)
{
    var_t params;
    char id[40];
    uint16_t i;

    if (root == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (var_object_new(root) == NULL) {
        return GATEWAY_ERR_IO;
    }
    make_msg_id(id, sizeof(id));
    if (!var_object_put_str(root, "id", id)) {
        var_free(root);
        return GATEWAY_ERR_IO;
    }

    if (var_object_new(&params) == NULL) {
        var_free(root);
        return GATEWAY_ERR_IO;
    }
    for (i = 0U; i < count; i++) {
        if (!var_object_put_var(&params, keys[i], &vals[i]->value)) {
            var_free(&params);
            var_free(root);
            return GATEWAY_ERR_IO;
        }
    }
    if (!var_object_put_var(root, "params", &params)) {
        var_free(&params);
        var_free(root);
        return GATEWAY_ERR_IO;
    }
    var_free(&params);
    if (!var_object_put_int64(root, "time",
                              (int64_t)(ros_tick_get() + 1700000000000ULL))) {
        var_free(root);
        return GATEWAY_ERR_IO;
    }
    return GATEWAY_OK;
}

/*
 * 收集待上报值到并行数组，最多 max 个。
 * 过滤规则：仅上报质量 GOOD 的值；force=false 时还要求 dirty。
 * 返回收集数量（可能为 0）。
 * 注意：keys 指向值表内部的 key 字符串、vals 指向值表节点，
 *       只在本次持锁区间内有效；调用方必须持 gateway_lock。
 */
static uint16_t collect_values(gateway_dev_t *dev, bool force,
                               const char **keys, value_t **vals,
                               uint16_t max)
{
    map_iter_t it;
    map_item_t item;
    uint16_t n = 0U;

    map_iter_begin(&dev->values, &it);
    while (map_iter_next(&it, &item) && n < max) {
        value_t *val = (value_t *)item.value;

        if (val == NULL || val->qual != VALUE_Q_GOOD) {
            continue;
        }
        if (!force && !val->dirty) {
            continue;
        }
        keys[n] = item.key;
        vals[n] = val;
        n++;
    }
    return n;
}

/*
 * 组包实现：收集单台设备的值 -> 构造 var_t -> 序列化到 buf。
 * 参数：dev 设备；force 是否忽略 dirty；buf/cap JSON 输出缓冲。
 * 返回：写入字节数 / 0（没有可上报值）/ 负错误码（PARAM 或 IO）。
 * 并发：收集与 build_payload 在 gateway_lock 内完成（值表可能被采集任务修改），
 *       序列化在锁外执行，缩短临界区。
 * 所有权：root 在本函数内构造并释放，调用方只拿到文本。
 */
static int gateway_uplink_build_json_impl(const gateway_dev_t *dev, bool force, char *buf,
                         uint32_t cap)
{
    const char *keys[GATEWAY_MAX_POINTS];
    value_t *vals[GATEWAY_MAX_POINTS];
    string_stream_t ss;
    var_t root;
    uint16_t n;
    int len;

    if (dev == NULL || buf == NULL || cap == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_lock();
    n = collect_values((gateway_dev_t *)dev, force, keys, vals,
                       (uint16_t)gateway_report_max_points());
    if (n == 0U) {
        gateway_unlock();
        return 0;
    }
    if (build_payload(keys, vals, n, &root) != GATEWAY_OK) {
        gateway_unlock();
        return GATEWAY_ERR_IO;
    }
    gateway_unlock();
    if (string_stream_open_write(&ss, buf, cap) != 0) {
        var_free(&root);
        return GATEWAY_ERR_PARAM;
    }
    len = var_to_json_stream(&root, (stream_t *)&ss);
    string_stream_close(&ss);
    var_free(&root);
    return (len < 0) ? GATEWAY_ERR_IO : len;
}

/* gateway_uplink_build_json_impl 的公开入口（便于测试直接调用）。 */
int gateway_uplink_build_json(const gateway_dev_t *dev, bool force, char *buf,
                         uint32_t cap)
{
    return gateway_uplink_build_json_impl(dev, force, buf, cap);
}

/*
 * 上报实现：遍历全部主站/设备，把待上报值按 max_points 分批组包发布。
 * 返回：已上报设备数；负数错误码（无主站 = PARAM）。
 * 主题格式："$thing/<device_id>/property/report"，payload 为 JSON 文本。
 * 数据流：值表 -> collect（持锁）-> build_payload（持锁）-> 序列化（锁外）->
 *         master_publish_topic；发布成功后才清 dirty，失败保留以便重试。
 * 边界：平台离线时直接返回 0 且保留 dirty；单设备分多帧时逐帧推进 off。
 * 注意：任一次发布失败立即返回已发送设备数（可能为 0），剩余值保持 dirty。
 */
static int gateway_uplink_report_impl(bool force)
{
    char topic[96];
    char payload[512];
    const char *keys[GATEWAY_MAX_POINTS];
    value_t *vals[GATEWAY_MAX_POINTS];
    uint32_t mcount;
    uint32_t i;
    int sent = 0;

    mcount = gateway_master_count();
    if (mcount == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    if (!master_is_online()) {
        return 0;                          /* 离线：保留 dirty */
    }

    for (i = 0U; i < mcount; i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
            gateway_dev_t *dev = (pp != NULL) ? *pp : NULL;
            uint16_t total;
            uint16_t off = 0U;
            bool any = false;

            if (dev == NULL || dev->base.disabled || dev->value_count == 0U ||
                dev->model == NULL) {
                continue;
            }
            gateway_lock();
            total = collect_values(dev, force, keys, vals,
                                   (uint16_t)GATEWAY_MAX_POINTS);
            gateway_unlock();
            while (off < total) {
                uint16_t n = (uint16_t)(total - off);
                string_stream_t ss;
                var_t root;
                int rc;
                int len;

                if (n > gateway_report_max_points()) {
                    n = gateway_report_max_points();
                }
                gateway_lock();
                rc = build_payload(&keys[off], &vals[off], n, &root);
                gateway_unlock();
                if (rc != GATEWAY_OK) {
                    break;
                }
                if (string_stream_open_write(&ss, payload, sizeof(payload)) !=
                    0) {
                    var_free(&root);
                    break;
                }
                len = var_to_json_stream(&root, (stream_t *)&ss);
                string_stream_close(&ss);
                var_free(&root);
                if (len <= 0) {
                    break;
                }
                (void)snprintf(topic, sizeof(topic),
                                 "$thing/%s/property/report", dev->base.id);
                if (master_publish_topic(topic, payload, (uint32_t)len) != 0) {
                    return sent;
                }
                any = true;
                for (uint16_t j = 0U; j < n; j++) {
                    vals[off + j]->dirty = false;
                }
                off = (uint16_t)(off + n);
            }
            if (any) {
                sent++;
            }
        }
    }
    return sent;
}

/* gateway_uplink_report_impl 的公开入口。 */
int gateway_uplink_report(bool force)
{
    return gateway_uplink_report_impl(force);
}

/* ============================== 下行 ============================== */

/* property/get 应答：返回全部有效属性（键为 "设备.属性"） */
/*
 * 键名拼接为 "<dev_id>.<key>"，长度取 ID_MAX + KEY_MAX + 2（'.' 与 NUL）。
 * 只收录质量 GOOD 的值；数据对象在锁内构造，回复（可能阻塞）在锁外执行。
 * 所有权：data 在本函数内释放，master_reply 只读取。
 */
static void reply_status(const char *topic, const var_t *req)
{
    var_t data;
    char key[GATEWAY_ID_MAX + GATEWAY_KEY_MAX + 2U];
    uint32_t i;

    gateway_lock();
    if (var_object_new(&data) == NULL) {
        gateway_unlock();
        return;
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
            map_iter_t it;
            map_item_t item;

            if (d == NULL) {
                continue;
            }
            map_iter_begin(&d->values, &it);
            while (map_iter_next(&it, &item)) {
                value_t *val = (value_t *)item.value;

                if (val == NULL || val->qual != VALUE_Q_GOOD) {
                    continue;
                }
                (void)snprintf(key, sizeof(key), "%s.%s", d->base.id,
                                 item.key);
                (void)var_object_put_var(&data, key, &val->value);
            }
        }
    }
    gateway_unlock();

    (void)master_reply(topic, req, 1, "success", &data);
    var_free(&data);
}

/*
 * 处理 service 调用：支持 "poll"/"gw.poll"（立即采集一次）与
 * "report"/"gw.report"（强制上报），未知服务返回错误应答。
 * 返回 void；应答通过 master_reply 发出（成功标志由结果决定）。
 */
static void on_service(const char *topic, const var_t *req)
{
    const char *svc = var_object_get_str(req, "service");

    if (svc == NULL) {
        svc = "";
    }
    if ((strcasecmp(svc, "poll") == 0) || (strcasecmp(svc, "gw.poll") == 0)) {
        int n = gateway_poll_once(NULL);

        (void)master_reply(topic, req, (n >= 0) ? 1 : 0,
                           (n >= 0) ? "success" : "poll failed", NULL);
        return;
    }
    if ((strcasecmp(svc, "report") == 0) || (strcasecmp(svc, "gw.report") == 0)) {
        (void)gateway_uplink_report(true);
        (void)master_reply(topic, req, 1, "success", NULL);
        return;
    }
    (void)master_reply(topic, req, 0, "unknown service", NULL);
}

/* 在全部设备中定位属性：
 *   "dev_id.key" 指定设备；否则按属性名在各设备值表中全局匹配。 */
/*
 * 返回 true 且写出 dev_out/key_out；找不到或同名属性跨设备（歧义）返回 false。
 * key_out 指向 name 内部（".key" 之后），故 name 的生命周期需覆盖本次调用。
 * 边界：点号在首字符或末尾时不视为设备前缀（如 ".a"/"dev."）。
 */
static bool find_property(const char *name, gateway_dev_t **dev_out,
                          const char **key_out)
{
    gateway_dev_t *found = NULL;
    const char *key = name;
    const char *dot;
    uint32_t i;

    if (name == NULL || name[0] == '\0') {
        return false;
    }
    dot = strchr(name, '.');
    if (dot != NULL && dot != name && dot[1] != '\0') {
        char id[GATEWAY_ID_MAX];
        size_t n = (size_t)(dot - name);

        if (n < sizeof(id)) {
            memcpy(id, name, n);
            id[n] = '\0';
            found = gateway_device_find(id);
            key = dot + 1;
        }
    }
    if (found == NULL) {
        bool ambiguous = false;

        for (i = 0U; i < gateway_master_count() && !ambiguous; i++) {
            gateway_master_t *m = gateway_master_at(i);
            uint32_t k;

            if (m == NULL) {
                continue;
            }
            for (k = 0U; k < vec_size(&m->devs); k++) {
                gateway_dev_t **pp = (gateway_dev_t **)vec_at(&m->devs, k);
                gateway_dev_t *d = (pp != NULL) ? *pp : NULL;

                if (d == NULL || gateway_dev_value(d, key) == NULL) {
                    continue;
                }
                if (found == NULL) {
                    found = d;
                } else if (found != d) {
                    ambiguous = true;   /* 同名属性跨设备：必须用 dev.key */
                    break;
                }
            }
        }
        if (ambiguous) {
            return false;
        }
    }
    if (found == NULL) {
        return false;
    }
    *dev_out = found;
    *key_out = key;
    return true;
}

/*
 * 单个属性的下行写入（var_object_foreach 回调）。
 * 参数：name 属性名（可带 "dev." 前缀）；value 目标值；
 *       ctx 指向调用方的成功标志 int（任一失败置 0）。
 * 返回 true 继续遍历（即使失败也不中断，尽量写入更多属性）。
 * 注意：BOOL 先转 int32 再写（网关值表只存数值）；
 *       tmp 为栈上临时 var，仅本次调用有效。
 * 并发：调用方（on_property_set）已持 gateway_lock。
 */
static bool set_property_one(const char *name, const var_t *value, void *ctx)
{
    gateway_dev_t *dev;
    const char *key;
    int *ok = (int *)ctx;
    var_t tmp;

    if (value == NULL || !find_property(name, &dev, &key)) {
        *ok = 0;
        return true;
    }
    if (value->type == VAR_BOOL) {
        var_init(&tmp);
        var_set_int32(&tmp, value->value.b ? 1 : 0);
        value = &tmp;
    }
    if (gateway_master_write(dev->master, dev->base.id, key, value) !=
        GATEWAY_OK) {
        *ok = 0;
    }
    return true;
}

/*
 * property/set 下行处理：解析 params 对象 -> 逐个属性写入设备 -> 统一应答。
 * params 非对象时返回 "invalid params"；部分属性失败时整体应答 ok=0，
 * 但已成功写入的属性不会回滚（写操作本身不可撤销）。
 * 并发：遍历写入期间持 gateway_lock，避免与采集任务并发修改值表。
 */
static void on_property_set(master_cmd_e cmd, const char *topic,
                            const var_t *msg, void *user)
{
    const var_t *params;
    int ok = 1;

    (void)cmd;
    (void)user;

    params = (msg != NULL) ? var_object_get(msg, "params") : NULL;
    if (params == NULL || params->type != VAR_OBJECT) {
        (void)master_reply(topic, msg, 0, "invalid params", NULL);
        return;
    }
    gateway_lock();
    (void)var_object_foreach(params, set_property_one, &ok);
    gateway_unlock();
    (void)master_reply(topic, msg, ok, (ok != 0) ? "success" : "write failed",
                       NULL);
}

/* property/get 回调：msg 有效时构造全量状态应答（见 reply_status）。 */
static void on_property_get(master_cmd_e cmd, const char *topic,
                            const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;

    if (msg != NULL) {
        reply_status(topic, msg);
    }
}

/* service/call 回调：转交 on_service 分派具体服务。 */
static void on_service_call(master_cmd_e cmd, const char *topic,
                            const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;

    if (msg != NULL) {
        on_service(topic, msg);
    }
}

/*
 * setting/set 下行：读取 config.report.interval（秒）与 max_points 并应用。
 * interval 会转换为毫秒；上限按 0x7FFFFFFF/1000 校验，防止 32 位乘法溢出。
 * 非法 interval 直接应答错误并返回，不再处理 max_points。
 * 参数越界（非正、过大）时保持原值（set_report_* 内部还会二次过滤）。
 */
static void on_setting_set(master_cmd_e cmd, const char *topic,
                           const var_t *msg, void *user)
{
    const var_t *cfg;
    const var_t *report;
    const var_t *v;
    int32_t iv;

    (void)cmd;
    (void)user;

    cfg = (msg != NULL) ? var_object_get(msg, "config") : NULL;
    report = (cfg != NULL) ? var_object_get(cfg, "report") : NULL;
    if (report != NULL) {
        v = var_object_get(report, "interval");
        if (v != NULL && var_to_int32(v, &iv)) {
            /* 秒 → 毫秒：限制上限避免 32 位乘法溢出 */
            if (iv <= 0 || iv > (int32_t)(0x7FFFFFFFU / 1000U)) {
                (void)master_reply(topic, msg, 0, "invalid interval", NULL);
                return;
            }
            gateway_set_report_period((uint32_t)iv * 1000U);
        }
        v = var_object_get(report, "max_points");
        if (v != NULL && var_to_int32(v, &iv) && iv > 0 && iv <= 100) {
            gateway_set_report_max_points((uint8_t)iv);
        }
    }
    (void)master_reply(topic, msg, 1, "success", NULL);
}

/*
 * setting/get 上行：返回 config.report 的当前值（interval 以秒计）。
 * 分配失败时静默返回（不回复），避免在内存紧张时继续占用堆。
 * 所有权：data/report 均在本函数内释放。
 */
static void on_setting_get(master_cmd_e cmd, const char *topic,
                           const var_t *msg, void *user)
{
    var_t data;
    var_t report;

    (void)cmd;
    (void)user;

    if (var_object_new(&data) == NULL) {
        return;
    }
    if (var_object_new(&report) != NULL) {
        (void)var_object_put_int32(&report, "interval",
                                   (int32_t)(gateway_report_period_ms() /
                                             1000U));
        (void)var_object_put_int32(&report, "max_points",
                                   (int32_t)gateway_report_max_points());
        (void)var_object_put_var(&data, "report", &report);
        var_free(&report);
    }
    (void)master_reply(topic, msg, 1, "success", &data);
    var_free(&data);
}

/* 网关不维护本地数据库：仍回复 ACK，但明确返回不支持 */
static void on_database_sync(master_cmd_e cmd, const char *topic,
                             const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;
    (void)master_reply(topic, msg, 0, "not supported", NULL);
}

/* database 加载请求：网关无本地库，仍回复 ACK 但标记不支持。 */
static void on_database_load(master_cmd_e cmd, const char *topic,
                             const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;
    (void)master_reply(topic, msg, 0, "not supported", NULL);
}

/* 未知主题（主要是各类上报的 response）：不回复，避免 ACK 循环 */
/*
 * 空实现是刻意的：若对平台应答再回 ACK，会形成无限往返。
 */
static void on_unknown(master_cmd_e cmd, const char *topic,
                       const var_t *msg, void *user)
{
    (void)cmd;
    (void)topic;
    (void)msg;
    (void)user;
}

/*
 * 挂接网关的全部下行回调到 master 模块（一次性设置）。
 * 未注册的字段保持 NULL，由 master 侧按无回调处理。
 */
void gateway_uplink_attach(void)
{
    master_callbacks_t cbs;

    memset(&cbs, 0, sizeof(cbs));
    cbs.property_set = on_property_set;
    cbs.property_get = on_property_get;
    cbs.service_call = on_service_call;
    cbs.setting_set = on_setting_set;
    cbs.setting_get = on_setting_get;
    cbs.database_sync = on_database_sync;
    cbs.database_load = on_database_load;
    cbs.unknown = on_unknown;
    master_set_callbacks(&cbs);
}
