/*
 * gateway.c - 采集网关主入口（全局单例，无 ctx）
 *
 * 负责：配置目录/上报参数、MFS 加载、示例写入、启停与状态查询。
 */

#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "fs.h"
#include "vfs.h"
#include "var.h"
#include "var_json.h"

#include <string.h>

/* ============================== 单例状态 ============================== */

static char     s_dir[GW_PATH_MAX];
static uint32_t s_report_period_ms;
static uint8_t  s_report_max_points;
static bool     s_inited;
static bool     s_loaded;

const char *gw_dir(void)
{
    return s_dir;
}

uint32_t gw_report_period_ms(void)
{
    return s_report_period_ms;
}

void gw_set_report_period(uint32_t ms)
{
    if (ms >= 1000U) {
        s_report_period_ms = ms;
    }
}

uint8_t gw_report_max_points(void)
{
    return s_report_max_points;
}

void gw_set_report_max_points(uint8_t n)
{
    if (n > 0U && n <= 100U) {
        s_report_max_points = n;
    }
}

bool gw_loaded(void)
{
    return s_loaded;
}

/* ============================== 文件读写 ============================== */

static int read_file(const char *path, char *buf, uint32_t cap)
{
    vfs_file_t f;
    uint32_t got = 0U;
    int rc;
    int32_t n;

    memset(&f, 0, sizeof(f));
    rc = vfs_open(path, FS_O_RDONLY, &f);
    if (rc != FS_OK) {
        return GW_ERR_IO;
    }
    while (got + 1U < cap) {
        n = vfs_read(&f, buf + got, cap - 1U - got);
        if (n <= 0) {
            break;
        }
        got += (uint32_t)n;
    }
    (void)vfs_close(&f);
    buf[got] = '\0';
    return (got > 0U) ? (int)got : GW_ERR_IO;
}

static int write_file(const char *path, const char *data, uint32_t len)
{
    vfs_file_t f;
    int rc;

    memset(&f, 0, sizeof(f));
    rc = vfs_open(path, FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY, &f);
    if (rc != FS_OK) {
        return GW_ERR_IO;
    }
    rc = (vfs_write(&f, data, len) == (int32_t)len) ? GW_OK : GW_ERR_IO;
    (void)vfs_close(&f);
    return rc;
}

/* ============================== 生命周期 ============================== */

int gw_init(const char *dir)
{
    gw_master_reset();
    gw_model_reset();
    str_copy(s_dir, sizeof(s_dir),
             (dir != NULL && dir[0] != '\0') ? dir : GW_DEFAULT_DIR);
    s_report_period_ms = GW_DEFAULT_REPORT;
    s_report_max_points = GW_REPORT_MAX_POINTS;
    s_loaded = false;
    s_inited = true;

    gw_uplink_attach();
    return GW_OK;
}

int gw_load_devices_json(const char *json, uint32_t len)
{
    char *sb;
    var_t root;
    const var_t *links;
    const var_t *devices;
    const var_t *report;
    uint32_t i;
    int rc = GW_OK;

    if (json == NULL || len == 0U) {
        return GW_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gw_init(NULL);
    }
    sb = (char *)ros_mem_malloc(GW_JSON_MAX);
    if (sb == NULL) {
        return GW_ERR_IO;
    }
    if (!var_from_json_ex(json, &root, sb, GW_JSON_MAX)) {
        ros_mem_free(sb);
        return GW_ERR_JSON;
    }

    gw_master_reset();
    gw_model_reset();

    links = var_object_get(&root, "links");
    for (i = 0U; i < ((links != NULL && links->type == VAR_ARRAY)
                          ? var_array_size(links) : 0U); i++) {
        if (gw_master_add(var_array_get(links, i)) == NULL) {
            rc = GW_ERR_LIMIT;
            goto out;
        }
    }

    devices = var_object_get(&root, "devices");
    for (i = 0U; i < ((devices != NULL && devices->type == VAR_ARRAY)
                          ? var_array_size(devices) : 0U); i++) {
        const var_t *it = var_array_get(devices, i);
        const var_t *lv = var_object_get(it, "link_id");
        const char *link_id =
            (lv != NULL && lv->type == VAR_STRING) ? lv->value.s : NULL;
        gw_master_t *m = (link_id != NULL) ? gw_master_find(link_id) : NULL;

        if (m == NULL) {
            m = gw_master_at(0U);          /* 未指定链路：挂第一个主站 */
        }
        if (m == NULL || gw_dev_add(m, it) == NULL) {
            rc = GW_ERR_LIMIT;
            goto out;
        }
    }

    report = var_object_get(&root, "report");
    if (report != NULL && report->type == VAR_OBJECT) {
        const var_t *p = var_object_get(report, "period_ms");
        const var_t *mp = var_object_get(report, "max_points");

        if (p != NULL && p->type == VAR_INT32 && p->value.i32 >= 1000) {
            s_report_period_ms = (uint32_t)p->value.i32;
        }
        if (mp != NULL && mp->type == VAR_INT32 && mp->value.i32 > 0 &&
            mp->value.i32 <= 100) {
            s_report_max_points = (uint8_t)mp->value.i32;
        }
    }

    s_loaded = true;

out:
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}

int gw_load_model_json(const char *model_id, const char *json, uint32_t len,
                       const char *dev_id)
{
    gw_model_t *m;
    gw_dev_t *dev;

    if (!s_inited) {
        (void)gw_init(NULL);
    }
    m = gw_model_load(model_id, json, len);
    if (m == NULL) {
        return GW_ERR_JSON;
    }
    dev = gw_dev_find(dev_id);
    if (dev == NULL) {
        return GW_ERR_NODEV;
    }
    return gw_dev_bind(dev, m);
}

/* 读取设备对应的物模型文件（已存在则直接复用） */
static int load_model_for(gw_dev_t *dev)
{
    gw_model_t *m;
    char path[GW_PATH_MAX];
    char *buf;
    int rc;

    m = gw_model_find(dev->model_id);
    if (m != NULL) {
        return gw_dev_bind(dev, m);
    }

    buf = (char *)ros_mem_malloc(GW_JSON_MAX);
    if (buf == NULL) {
        return GW_ERR_IO;
    }
    (void)str_printf(path, sizeof(path), "%s/model/%s.json", s_dir,
                     dev->model_id);
    rc = read_file(path, buf, GW_JSON_MAX);
    if (rc > 0) {
        m = gw_model_load(dev->model_id, buf, (uint32_t)rc);
        rc = (m != NULL) ? GW_OK : GW_ERR_MODEL;
    } else {
        rc = GW_ERR_MODEL;
    }
    ros_mem_free(buf);
    if (rc != GW_OK) {
        return rc;
    }
    return gw_dev_bind(dev, m);
}

int gw_load(void)
{
    char path[GW_PATH_MAX];
    char *buf;
    int rc;
    uint32_t i;
    bool model_missing = false;

    if (!s_inited) {
        (void)gw_init(NULL);
    }
    buf = (char *)ros_mem_malloc(GW_JSON_MAX);
    if (buf == NULL) {
        return GW_ERR_IO;
    }
    (void)str_printf(path, sizeof(path), "%s/devices.json", s_dir);
    rc = read_file(path, buf, GW_JSON_MAX);
    if (rc <= 0) {
        ros_mem_free(buf);
        return GW_ERR_IO;
    }
    rc = gw_load_devices_json(buf, (uint32_t)rc);
    ros_mem_free(buf);
    if (rc != GW_OK) {
        return rc;
    }

    for (i = 0U; i < gw_master_count(); i++) {
        gw_master_t *m = gw_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gw_dev_t *dev = (gw_dev_t *)vec_at(&m->devs, k);

            if (dev == NULL || dev->model_id[0] == '\0') {
                continue;
            }
            if (load_model_for(dev) != GW_OK) {
                model_missing = true;
            }
        }
    }
    return model_missing ? GW_ERR_MODEL : GW_OK;
}

/* ============================== 示例数据 ============================== */

static const char S_SAMPLE_DEVICES[] =
    "{\n"
    "  \"links\": [\n"
    "    {\"id\":\"tcp-1\",\"protocol\":\"modbus-tcp\",\"host\":\"127.0.0.1\","
    "\"port\":15020,\"timeout_ms\":800}\n"
    "  ],\n"
    "  \"devices\": [\n"
    "    {\"id\":\"meter-1\",\"sn\":\"SN0001\",\"name\":\"演示电表1\","
    "\"model_id\":\"demo-meter\",\"link_id\":\"tcp-1\",\"address\":\"1\","
    "\"period_ms\":2000},\n"
    "    {\"id\":\"meter-2\",\"sn\":\"SN0002\",\"name\":\"演示电表2\","
    "\"model_id\":\"demo-meter\",\"link_id\":\"tcp-1\",\"address\":\"2\","
    "\"period_ms\":3000}\n"
    "  ],\n"
    "  \"report\": {\"period_ms\": 30000, \"max_points\": 20}\n"
    "}\n";

static const char S_SAMPLE_MODEL[] =
    "{\n"
    "  \"protocol\": \"modbus\",\n"
    "  \"pollers\": [\n"
    "    {\"register\":\"holding_register\",\"address\":\"0\",\"length\":4}\n"
    "  ],\n"
    "  \"properties\": [\n"
    "    {\"key\":\"temperature\",\"name\":\"温度\",\"type\":\"float\","
    "\"unit\":\"℃\",\"precision\":1,\"mode\":\"r\","
    "\"register\":\"holding_register\",\"address\":\"0\","
    "\"format\":\"int16\",\"rate\":0.1},\n"
    "    {\"key\":\"humidity\",\"name\":\"湿度\",\"type\":\"float\","
    "\"unit\":\"%RH\",\"precision\":0,\"mode\":\"r\","
    "\"register\":\"holding_register\",\"address\":\"1\","
    "\"format\":\"uint16\",\"rate\":0.1},\n"
    "    {\"key\":\"voltage\",\"name\":\"电压\",\"type\":\"float\","
    "\"unit\":\"V\",\"precision\":2,\"mode\":\"r\","
    "\"register\":\"holding_register\",\"address\":\"2\","
    "\"format\":\"float32\",\"little_endian\":true},\n"
    "    {\"key\":\"relay\",\"name\":\"继电器\",\"type\":\"bool\","
    "\"mode\":\"rw\",\"register\":\"holding_register\",\"address\":\"0\","
    "\"format\":\"uint16\",\"bit\":3}\n"
    "  ]\n"
    "}\n";

int gw_write_sample(void)
{
    char path[GW_PATH_MAX];
    int rc;

    if (!s_inited) {
        (void)gw_init(NULL);
    }
    (void)vfs_mkdir(s_dir);
    (void)str_printf(path, sizeof(path), "%s/model", s_dir);
    (void)vfs_mkdir(path);

    (void)str_printf(path, sizeof(path), "%s/devices.json", s_dir);
    rc = write_file(path, S_SAMPLE_DEVICES,
                    (uint32_t)(sizeof(S_SAMPLE_DEVICES) - 1U));
    if (rc != GW_OK) {
        return rc;
    }
    (void)str_printf(path, sizeof(path), "%s/model/demo-meter.json", s_dir);
    return write_file(path, S_SAMPLE_MODEL,
                      (uint32_t)(sizeof(S_SAMPLE_MODEL) - 1U));
}

/* ============================== 启停 ============================== */

int gw_start(void)
{
    int rc;

    if (!s_loaded) {
        rc = gw_load();
        if (rc != GW_OK && rc != GW_ERR_MODEL) {
            return rc;
        }
    }
    if (gw_master_open_all() != GW_OK) {
        return GW_ERR_BUS;
    }
    gw_uplink_attach();
    return gw_poll_task_start();
}

void gw_stop(void)
{
    gw_poll_task_stop();
    gw_master_close_all();
}

int gw_task_start(void)
{
    return gw_start();
}

void gw_task_stop(void)
{
    gw_stop();
}

/* ============================== 便捷封装 ============================== */

int gw_poll_once(const char *dev_id)
{
    return gw_poll_run(dev_id);
}

int gw_report(bool force)
{
    return gw_uplink_report(force);
}

void gw_mark_dirty(const char *dev_id, bool force)
{
    gw_poll_mark_dirty(dev_id, force);
}

const gw_dev_t *gw_find_dev(const char *id)
{
    return gw_dev_find(id);
}

uint8_t gw_online_count(void)
{
    return gw_dev_online_count();
}

int gw_status(char *buf, uint32_t cap)
{
    return gw_poll_status(buf, cap);
}
