/*
 * gateway_uplink.c - 平台上行（遍历主站/设备的值表）与下行
 */

#include "gateway_uplink.h"
#include "gateway_master.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "master.h"
#include "var.h"
#include "var_json.h"
#include "string_stream.h"

#include <string.h>

/* ============================== 组包 ============================== */

static void make_msg_id(char *buf, uint32_t cap)
{
    static uint32_t seq;

    (void)str_printf(buf, cap, "gw-%08x%04x", (unsigned)ros_tick_get(),
                     (unsigned)(seq++ & 0xFFFFU));
}

/* 组包：id + params + time（只构造 var_t，JSON 文本由调用方用 var_json 生成） */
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

int gateway_uplink_build_json(const gateway_dev_t *dev, bool force, char *buf,
                         uint32_t cap)
{
    return gateway_uplink_build_json_impl(dev, force, buf, cap);
}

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
                (void)str_printf(topic, sizeof(topic),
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

int gateway_uplink_report(bool force)
{
    return gateway_uplink_report_impl(force);
}

/* ============================== 下行 ============================== */

/* property/get 应答：返回全部有效属性（键为 "设备.属性"） */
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
                (void)str_printf(key, sizeof(key), "%s.%s", d->base.id,
                                 item.key);
                (void)var_object_put_var(&data, key, &val->value);
            }
        }
    }
    gateway_unlock();

    (void)master_reply(topic, req, 1, "success", &data);
    var_free(&data);
}

static void on_service(const char *topic, const var_t *req)
{
    const char *svc = var_object_get_str(req, "service");

    if (svc == NULL) {
        svc = "";
    }
    if (str_icmp(svc, "poll") || str_icmp(svc, "gw.poll")) {
        int n = gateway_poll_once(NULL);

        (void)master_reply(topic, req, (n >= 0) ? 1 : 0,
                           (n >= 0) ? "success" : "poll failed", NULL);
        return;
    }
    if (str_icmp(svc, "report") || str_icmp(svc, "gw.report")) {
        (void)gateway_uplink_report(true);
        (void)master_reply(topic, req, 1, "success", NULL);
        return;
    }
    (void)master_reply(topic, req, 0, "unknown service", NULL);
}

/* 在全部设备中定位属性：
 *   "dev_id.key" 指定设备；否则按属性名在各设备值表中全局匹配。 */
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

static void on_property_get(master_cmd_e cmd, const char *topic,
                            const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;

    if (msg != NULL) {
        reply_status(topic, msg);
    }
}

static void on_service_call(master_cmd_e cmd, const char *topic,
                            const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;

    if (msg != NULL) {
        on_service(topic, msg);
    }
}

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

static void on_database_load(master_cmd_e cmd, const char *topic,
                             const var_t *msg, void *user)
{
    (void)cmd;
    (void)user;
    (void)master_reply(topic, msg, 0, "not supported", NULL);
}

/* 未知主题（主要是各类上报的 response）：不回复，避免 ACK 循环 */
static void on_unknown(master_cmd_e cmd, const char *topic,
                       const var_t *msg, void *user)
{
    (void)cmd;
    (void)topic;
    (void)msg;
    (void)user;
}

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
