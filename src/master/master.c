/*
 * master.c - IoT-DMP 平台接入实现（MQTT 3.1.1）
 *
 * 组成：
 *   - 连接：HMAC-MD5 鉴权 + CONNECT/CONNACK，订阅 7 个下行主题；
 *   - 下行：var_from_json_ex() 解析完整 JSON，按主题分发到 master_callbacks_t；
 *   - 上行：var_t 组织报文，var_to_json() 序列化后发布；
 *   - 维护：master_tick() 中处理入站、心跳与断线重连。
 *
 * 说明：
 *   - 顶层主题为 "$thing/{device_id}"，所有报文均为紧凑 JSON；
 *   - 下行字符串存放在 dispatch 的栈上 arena 中，仅在回调期间有效；
 *   - Payload 缓冲固定，超长报文会被截断；
 *   - 单实例、非线程安全。
 */

#include "master.h"

#include "config.h"
#include "log.h"
#include "mqtt.h"
#include "ros.h"
#include "ros_mem.h"
#include "ros_task.h"
#include "ros_sched.h"
#include "ros_mutex.h"
#include "ros_port.h"
#include "ros_wait.h"
#include "common.h"
#include "strings.h"

#include <string.h>

/* master 独立任务：连接/收发/心跳都不再占用应用主循环 */
#ifndef MASTER_TASK_STACK
#define MASTER_TASK_STACK   4096U
#endif
#ifndef MASTER_TASK_PRIO
#define MASTER_TASK_PRIO    6U
#endif
#ifndef MASTER_TASK_PERIOD_MS
#define MASTER_TASK_PERIOD_MS 10U
#endif

/* 下行主题后缀（不含前缀） */
static const char *const k_down_suffix[] = {
    "property/set",
    "property/get",
    "service/call",
    "setting/set",
    "setting/get",
    "database/sync",
    "database/load"
};

typedef struct {
    bool     inited;
    bool     online;
    uint16_t port;
    uint16_t keepalive_s;
    bool     clean_session;

    char host[MASTER_HOST_MAX];
    char device_id[MASTER_ID_MAX];
    char model_id[MASTER_ID_MAX];
    char model_secret[MASTER_SECRET_MAX];
    char password[33];
    char prefix[MASTER_ID_MAX + 16U];   /* "$thing/{device_id}" */

    mqtt_client_t mqtt;
    master_callbacks_t cbs;

    /* 下行 JSON 字符串暂存区（单实例，非并发）：放上下文避免每条报文
     * 在任务栈上重复开辟 384B。 */
    char down_arena[MASTER_PAYLOAD_MAX];

    uint32_t next_seq;
    uint32_t last_attempt;
    uint32_t last_ping;
    uint32_t retry_ms;                  /* 当前重连退避间隔 */
} master_ctx_t;

static master_ctx_t s_m;

/* MQTT 客户端互斥：master 任务与网关任务（上报/下行回复）共享同一连接。
 * 同一任务内可重入（master 任务在回调里再次发布时不会自锁）。 */
static ros_mutex_t s_mqtt_mutex;
static ros_task_t *s_mqtt_owner;
static uint32_t    s_mqtt_depth;
static bool        s_mqtt_lock_ready;

static ros_task_t s_task;
static uint8_t    s_task_stack[MASTER_TASK_STACK];
static volatile bool s_running;
static bool s_task_started;

static void master_task_entry(void *arg);

static void mqtt_lock(void)
{
    ros_task_t *cur = ros_current_task;

    if (cur == NULL) {
        return;
    }
    if (s_mqtt_owner == cur) {
        s_mqtt_depth++;
        return;
    }
    if (!s_mqtt_lock_ready) {
        ros_port_critical_enter();
        if (!s_mqtt_lock_ready && ros_mutex_init(&s_mqtt_mutex) == ROS_OK) {
            s_mqtt_lock_ready = true;
        }
        ros_port_critical_exit();
    }
    if (!s_mqtt_lock_ready) {
        return;
    }
    (void)ros_mutex_lock(&s_mqtt_mutex, ROS_TIMEOUT_FOREVER);
    s_mqtt_owner = cur;
    s_mqtt_depth = 1U;
}

static void mqtt_unlock(void)
{
    if (s_mqtt_owner == NULL || s_mqtt_owner != ros_current_task) {
        return;
    }
    if (s_mqtt_depth > 1U) {
        s_mqtt_depth--;
        return;
    }
    s_mqtt_depth = 0U;
    s_mqtt_owner = NULL;
    (void)ros_mutex_unlock(&s_mqtt_mutex);
}

void master_lock(void)
{
    mqtt_lock();
}

void master_unlock(void)
{
    mqtt_unlock();
}

/* ============================================================================
 * 工具
 * ==========================================================================*/

static int copy_str(char *dst, size_t cap, const char *src)
{
    size_t len;

    if (src == NULL) {
        return -1;
    }
    len = strlen(src);
    if (len == 0U || len >= cap) {
        return -1;
    }
    memcpy(dst, src, len + 1U);
    return 0;
}

/* 生成 UUID 形态的消息 id：时间 + 序号，保证单实例内递增唯一 */
static void make_id(char *out, uint32_t cap)
{
    uint32_t t = ros_tick_get();
    uint32_t s = ++s_m.next_seq;

    (void)str_printf(out, cap, "%08lx-%04lx-4%03lx-8%03lx-%08lx%04lx",
                     (unsigned long)t, (unsigned long)(s & 0xFFFFU),
                     (unsigned long)((t >> 8) & 0x0FFFU),
                     (unsigned long)((s >> 4) & 0x0FFFU),
                     (unsigned long)(t ^ s), (unsigned long)(s & 0xFFFFU));
}

/* 当前 Unix 毫秒；RTC 未校时也按默认时间上报 */
static int64_t now_ms(void)
{
    return (int64_t)ros_rtc_get_timestamp() * 1000;
}

/* ============================================================================
 * 发布
 * ==========================================================================*/

static int publish_full_topic(const char *topic, const char *payload,
                              uint32_t len)
{
    int rc;

    if (!s_m.online || topic == NULL || payload == NULL || len == 0U) {
        return -1;
    }
    mqtt_lock();
    rc = mqtt_publish(&s_m.mqtt, topic, payload, len, 1U, false);
    mqtt_unlock();
    return rc;
}

/* 向任意主题发布原始 JSON（供网关按子设备主题上报） */
int master_publish_topic(const char *topic, const char *payload, uint32_t len)
{
    return publish_full_topic(topic, payload, len);
}

static int publish_full_topic_var(const char *topic, const var_t *root)
{
    char *text;
    int rc;

    if (topic == NULL || root == NULL) {
        return -1;
    }
    text = var_to_json(root);
    if (text == NULL) {
        return -1;
    }
    rc = publish_full_topic(topic, text, (uint32_t)strlen(text));
    var_free_json(text);
    return rc;
}

static int publish_suffix_var(const char *suffix, const var_t *root)
{
    char topic[96];

    if (suffix == NULL) {
        return -1;
    }
    if ((size_t)str_printf(topic, sizeof(topic), "%s/%s",
                           s_m.prefix, suffix) >= sizeof(topic)) {
        return -1;
    }
    return publish_full_topic_var(topic, root);
}

static int publish_payload(const char *suffix, const char *payload,
                           uint32_t len)
{
    char topic[96];

    if (suffix == NULL || payload == NULL) {
        return -1;
    }
    if ((size_t)str_printf(topic, sizeof(topic), "%s/%s",
                           s_m.prefix, suffix) >= sizeof(topic)) {
        return -1;
    }
    return publish_full_topic(topic, payload, len);
}

/* ============================================================================
 * 下行
 * ==========================================================================*/

static master_cmd_e suffix_to_cmd(const char *suffix)
{
    uint32_t i;

    for (i = 0U; i < (uint32_t)(sizeof(k_down_suffix) / sizeof(k_down_suffix[0]));
         i++) {
        if (strcmp(suffix, k_down_suffix[i]) == 0) {
            return (master_cmd_e)i;
        }
    }
    return MASTER_CMD_UNKNOWN;
}

/*
 * 合并非 NULL 的回调项：组件（网关）与应用的注册互不覆盖空槽位。
 * 需要在 master_init() 之后注册也可安全调用（不重置连接状态）。
 */
void master_set_callbacks(const master_callbacks_t *cbs)
{
    if (cbs == NULL) {
        return;
    }
    mqtt_lock();                        /* 防止与 master 任务分发并发修改 */
    if (cbs->property_set != NULL)  s_m.cbs.property_set = cbs->property_set;
    if (cbs->property_get != NULL)  s_m.cbs.property_get = cbs->property_get;
    if (cbs->service_call != NULL)  s_m.cbs.service_call = cbs->service_call;
    if (cbs->setting_set != NULL)   s_m.cbs.setting_set = cbs->setting_set;
    if (cbs->setting_get != NULL)   s_m.cbs.setting_get = cbs->setting_get;
    if (cbs->database_sync != NULL) s_m.cbs.database_sync = cbs->database_sync;
    if (cbs->database_load != NULL) s_m.cbs.database_load = cbs->database_load;
    if (cbs->unknown != NULL)       s_m.cbs.unknown = cbs->unknown;
    if (cbs->user != NULL)          s_m.cbs.user = cbs->user;
    mqtt_unlock();
}

static master_topic_cb pick_callback(const master_callbacks_t *cbs,
                                     master_cmd_e cmd)
{
    if (cbs == NULL) {
        return NULL;
    }
    switch (cmd) {
    case MASTER_CMD_PROPERTY_SET:  return cbs->property_set;
    case MASTER_CMD_PROPERTY_GET:  return cbs->property_get;
    case MASTER_CMD_SERVICE_CALL:  return cbs->service_call;
    case MASTER_CMD_SETTING_SET:   return cbs->setting_set;
    case MASTER_CMD_SETTING_GET:   return cbs->setting_get;
    case MASTER_CMD_DATABASE_SYNC: return cbs->database_sync;
    case MASTER_CMD_DATABASE_LOAD: return cbs->database_load;
    default:                       return cbs->unknown;
    }
}

static void dispatch(const char *topic, const uint8_t *payload, uint32_t len)
{
    master_cmd_e cmd;
    master_topic_cb cb;
    char raw[MASTER_PAYLOAD_MAX];
    var_t doc;
    size_t plen;

    if (topic == NULL || payload == NULL) {
        return;
    }
    plen = strlen(s_m.prefix);
    /* topic 可能短于 prefix：必须先比较长度，否则 topic[plen] 会越界读 */
    if (strlen(topic) <= plen ||
        strncmp(topic, s_m.prefix, plen) != 0 || topic[plen] != '/') {
        return;
    }
    if (len >= sizeof(raw)) {
        /* 超长报文截断后必然不是合法 JSON，直接丢弃并计数，不要假装解析 */
        LOG_WARN("master", "payload too long: %u >= %u",
              (unsigned)len, (unsigned)sizeof(raw));
        return;
    }
    memcpy(raw, payload, len);
    raw[len] = '\0';

    if (!var_from_json_ex(raw, &doc, s_m.down_arena, sizeof(s_m.down_arena))) {
        return;                         /* 非 JSON / 超长：丢弃 */
    }
    if (doc.type != VAR_OBJECT) {
        var_free(&doc);
        return;
    }

    cmd = suffix_to_cmd(topic + plen + 1U);

    cb = pick_callback(&s_m.cbs, cmd);
    if (cb != NULL) {
        cb(cmd, topic, &doc, s_m.cbs.user);
    } else if (cmd != MASTER_CMD_UNKNOWN) {
        (void)master_reply(topic, &doc, 1, "success", NULL);
    }

    var_free(&doc);
}

static void on_message(const char *topic, const uint8_t *payload, uint32_t len,
                       void *user)
{
    (void)user;
    dispatch(topic, payload, len);
}

/* ============================================================================
 * 连接
 * ==========================================================================*/

int master_init(const master_callbacks_t *cbs)
{
    s_m.inited = false;
    s_m.online = false;

    /* 配置类型由应用用 CFG_REGISTER(MASTER_CFG_KEY, ...) 注册；
     * cbs 为 NULL 时保留组件（网关）已注册的回调。 */
    master_set_callbacks(cbs);
    s_m.next_seq = 0U;
    s_m.last_attempt = 0U;
    s_m.retry_ms = MASTER_RETRY_MIN_MS;
    s_m.last_ping = 0U;

    (void)mqtt_client_init(&s_m.mqtt, on_message, NULL);
    s_m.inited = true;

    /* 独立任务处理连接/收发/心跳，避免阻塞应用主循环 */
    s_running = true;
    if (!s_task_started) {
        if (ros_task_create(&s_task, "master", MASTER_TASK_PRIO,
                            master_task_entry, NULL,
                            s_task_stack, sizeof(s_task_stack)) == ROS_OK) {
            s_task_started = true;
        } else {
            LOG_ERROR("master", "task create failed");
        }
    }
    return 0;
}

/* 读取 master_cfg_t（无记录时用默认值）并刷新 s_m 的连接参数 */
static int master_load_config(void)
{
    master_cfg_t local;
    master_cfg_t *cc = (master_cfg_t *)config_load(MASTER_CFG_KEY);
    int rc = 0;

    if (cc == NULL) {
        memset(&local, 0, sizeof(local));
        STRUCT_DEFAULTS(master_cfg_t, &local);
        cc = &local;
    }

    if (copy_str(s_m.host, sizeof(s_m.host), cc->host) != 0 ||
        copy_str(s_m.device_id, sizeof(s_m.device_id), cc->device_id) != 0 ||
        copy_str(s_m.model_id, sizeof(s_m.model_id), cc->model_id) != 0 ||
        copy_str(s_m.model_secret, sizeof(s_m.model_secret),
                 cc->model_secret) != 0) {
        rc = -1;
    } else {
        s_m.port = (cc->port != 0U) ? cc->port : 1883U;
        s_m.keepalive_s = (cc->keepalive_s != 0U) ? cc->keepalive_s : 60U;
        s_m.clean_session = cc->clean_session;

        if (master_auth_password(s_m.model_id, s_m.device_id,
                                 s_m.model_secret, s_m.password) != 0 ||
            (size_t)str_printf(s_m.prefix, sizeof(s_m.prefix), "$thing/%s",
                               s_m.device_id) >= sizeof(s_m.prefix)) {
            rc = -1;
        }
    }

    if (cc != &local) {
        ros_mem_free(cc);
    }
    return rc;
}

int master_start(void)
{
    mqtt_options_t opt;
    uint32_t i;
    uint32_t failures = 0U;
    int rc;

    if (!s_m.inited) {
        return NET_ERR_PARAM;
    }
    if (s_m.online) {
        return 0;
    }
    if (master_load_config() != 0) {
        return NET_ERR_PARAM;
    }

    (void)mqtt_client_init(&s_m.mqtt, on_message, NULL);
    memset(&opt, 0, sizeof(opt));
    opt.client_id = s_m.device_id;
    opt.username = s_m.model_id;
    opt.password = s_m.password;
    opt.keepalive_s = s_m.keepalive_s;
    opt.clean_session = s_m.clean_session;

    s_m.last_attempt = ros_tick_get();
    rc = mqtt_connect(&s_m.mqtt, s_m.host, s_m.port, &opt,
                      MASTER_CONNECT_TIMEOUT_MS);
    if (rc != NET_OK) {
        s_m.online = false;
        return rc;
    }

    for (i = 0U; i < (uint32_t)(sizeof(k_down_suffix) /
                                sizeof(k_down_suffix[0])); i++) {
        char topic[96];

        if ((size_t)str_printf(topic, sizeof(topic), "%s/%s",
                               s_m.prefix, k_down_suffix[i]) >= sizeof(topic)) {
            failures++;
            continue;
        }
        if (mqtt_subscribe(&s_m.mqtt, topic, 1U) != NET_OK) {
            failures++;
        }
    }

    s_m.online = true;
    s_m.last_ping = ros_tick_get();
    s_m.retry_ms = MASTER_RETRY_MIN_MS;
    return (failures == 0U) ? 0 : NET_ERR_IO;
}

void master_stop(void)
{
    s_running = false;
    mqtt_lock();
    if (s_m.inited && s_m.online) {
        (void)mqtt_disconnect(&s_m.mqtt);
    }
    s_m.online = false;
    mqtt_unlock();
}

bool master_is_online(void)
{
    return s_m.inited && s_m.online && mqtt_is_connected(&s_m.mqtt);
}

bool master_is_inited(void)
{
    return s_m.inited;
}

const char *master_host(void)
{
    return s_m.host;
}

uint16_t master_port(void)
{
    return s_m.port;
}

const char *master_device_id(void)
{
    return s_m.device_id;
}

const char *master_model_id(void)
{
    return s_m.model_id;
}

/* 网络侧是否已有待读数据。
 * 支持 select 的后端在无数据时跳过阻塞轮询，避免把同任务里的终端/Modbus
 * 处理拖住最多 MASTER_TICK_TIMEOUT_MS；不支持的后端保持原有阻塞轮询。 */
static bool master_input_ready(void)
{
    net_sock_t *socks[1];
    bool ready[1] = { false };
    int rc;

    if (!net_is_open(&s_m.mqtt.sock)) {
        return true;                    /* 让 mqtt_poll 报错并走重连 */
    }
    socks[0] = &s_m.mqtt.sock;
    rc = net_select(socks, 1U, 0U, ready);
    if (rc < 0) {
        return true;                    /* 不支持/失败：退回阻塞轮询 */
    }
    return ready[0];
}

static void master_tick_impl(void)
{
    uint32_t now;
    uint32_t keepalive_ms;
    int rc;

    if (!s_m.inited) {
        return;
    }

    if (!s_m.online) {
        uint32_t retry;

        now = ros_tick_get();
        if (s_m.last_attempt != 0U &&
            (uint32_t)(now - s_m.last_attempt) < s_m.retry_ms) {
            return;                     /* 重连退避中 */
        }
        rc = master_start();
        if (rc != NET_OK) {
            /* 失败：退避翻倍（1s → 2s → … → 30s 封顶） */
            retry = s_m.retry_ms * 2U;
            if (retry > MASTER_RETRY_MAX_MS || retry < s_m.retry_ms) {
                retry = MASTER_RETRY_MAX_MS;
            }
            s_m.retry_ms = retry;
            s_m.last_attempt = ros_tick_get();
            LOG_WARN("master", "connect failed (%d), retry in %u ms", rc,
                  (unsigned)retry);
            return;
        }
        LOG_INFO("master", "online: %s:%u id=%s", s_m.host, (unsigned)s_m.port,
              s_m.device_id);
    }

    if (master_input_ready()) {
        rc = mqtt_poll(&s_m.mqtt, MASTER_TICK_TIMEOUT_MS);
        if (rc == NET_ERR_CLOSED || rc == NET_ERR_IO) {
            s_m.online = false;
            s_m.retry_ms = MASTER_RETRY_MIN_MS;
            s_m.last_attempt = ros_tick_get();
            LOG_WARN("master", "offline (%d), retry in %u ms", rc,
                  (unsigned)MASTER_RETRY_MIN_MS);
            return;
        }
    }

    keepalive_ms = (uint32_t)s_m.keepalive_s * 1000U / 2U;
    now = ros_tick_get();
    if (s_m.last_ping != 0U && (uint32_t)(now - s_m.last_ping) >= keepalive_ms) {
        s_m.last_ping = now;
        (void)mqtt_ping(&s_m.mqtt);
    }
}

static void master_task_entry(void *arg)
{
    (void)arg;

    while (s_running) {
        mqtt_lock();
        master_tick_impl();
        mqtt_unlock();
        if (!s_running) {
            break;
        }
        ros_sleep_ms(MASTER_TASK_PERIOD_MS);
    }
    ros_task_exit();
}

void master_tick(void)
{
    /* 独立任务已接管收发；任务未创建时退回调用者上下文推进 */
    if (!s_task_started) {
        mqtt_lock();
        master_tick_impl();
        mqtt_unlock();
    }
}

/* ============================================================================
 * 上行
 * ==========================================================================*/

int master_reply(const char *topic, const var_t *req, int ret,
                 const char *message, const var_t *data)
{
    var_t root;
    char resp_topic[96];
    const char *id;
    int rc;

    if (topic == NULL) {
        return -1;
    }
    if ((size_t)str_printf(resp_topic, sizeof(resp_topic), "%s/response",
                           topic) >= sizeof(resp_topic)) {
        return -1;
    }
    id = (req != NULL) ? var_object_get_str(req, "id") : NULL;

    if (var_object_new(&root) == NULL) {
        return -1;
    }
    (void)var_object_put_str(&root, "id", (id != NULL) ? id : "");
    (void)var_object_put_int32(&root, "ret", (ret != 0) ? 1 : 0);
    (void)var_object_put_str(&root, "message",
                             (message != NULL) ? message : "");
    if (data != NULL) {
        (void)var_object_put_var(&root, "data", data);
    }

    rc = publish_full_topic_var(resp_topic, &root);
    var_free(&root);
    return rc;
}

int master_publish_suffix(const char *suffix, const char *payload, uint32_t len)
{
    return publish_payload(suffix, payload, len);
}

static int report_params(const char *suffix, const var_t *params)
{
    var_t root;
    char id[MASTER_ID_STR_MAX];
    int rc;

    if (!s_m.online) {
        return -1;
    }
    make_id(id, sizeof(id));

    if (var_object_new(&root) == NULL) {
        return -1;
    }
    (void)var_object_put_str(&root, "id", id);
    if (params != NULL) {
        (void)var_object_put_var(&root, "params", params);
    } else {
        var_t empty;

        if (var_object_new(&empty) != NULL) {
            (void)var_object_put_var(&root, "params", &empty);
            var_free(&empty);
        }
    }
    (void)var_object_put_int64(&root, "time", now_ms());

    rc = publish_suffix_var(suffix, &root);
    var_free(&root);
    return rc;
}

int master_report_property(const var_t *params)
{
    return report_params("property/report", params);
}

int master_report_status(const var_t *params)
{
    return report_params("status/report", params);
}

int master_report_event(const char *name, const char *type,
                        const var_t *params)
{
    var_t root;
    var_t event;
    char id[MASTER_ID_STR_MAX];
    int rc;

    if (!s_m.online || name == NULL || type == NULL) {
        return -1;
    }
    make_id(id, sizeof(id));

    if (var_object_new(&root) == NULL) {
        return -1;
    }
    if (var_object_new(&event) == NULL) {
        var_free(&root);
        return -1;
    }

    (void)var_object_put_str(&event, "name", name);
    (void)var_object_put_str(&event, "type", type);
    if (params != NULL) {
        (void)var_object_put_var(&event, "params", params);
    }
    (void)var_object_put_str(&root, "id", id);
    (void)var_object_put_var(&root, "event", &event);
    var_free(&event);

    rc = publish_suffix_var("event/report", &root);
    var_free(&root);
    return rc;
}

int master_report_ota(const char *task_id, const char *stage, int progress,
                      const char *error, const char *version)
{
    var_t root;
    char id[MASTER_ID_STR_MAX];
    int rc;

    if (!s_m.online || task_id == NULL || stage == NULL) {
        return -1;
    }
    make_id(id, sizeof(id));

    if (var_object_new(&root) == NULL) {
        return -1;
    }
    (void)var_object_put_str(&root, "id", id);
    (void)var_object_put_str(&root, "task_id", task_id);
    (void)var_object_put_str(&root, "stage", stage);
    (void)var_object_put_int32(&root, "progress", progress);
    (void)var_object_put_str(&root, "error", (error != NULL) ? error : "");
    (void)var_object_put_str(&root, "version",
                             (version != NULL) ? version : "");
    (void)var_object_put_int64(&root, "time", now_ms());

    rc = publish_suffix_var("ota/report", &root);
    var_free(&root);
    return rc;
}
