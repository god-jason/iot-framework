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
#include "var_json_file.h"

#include <string.h>

/* ============================== 单例状态 ============================== */

static char     s_dir[GATEWAY_PATH_MAX];
static uint32_t s_report_period_ms;
static uint8_t  s_report_max_points;
static bool     s_inited;
static bool     s_loaded;

const char *gateway_dir(void)
{
    return s_dir;
}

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

/* ============================== 文件读写 ============================== */

static int write_file(const char *path, const char *data, uint32_t len)
{
    vfs_file_t f;
    int rc;

    memset(&f, 0, sizeof(f));
    rc = vfs_open(path, FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY, &f);
    if (rc != FS_OK) {
        return GATEWAY_ERR_IO;
    }
    rc = (vfs_write(&f, data, len) == (int32_t)len) ? GATEWAY_OK : GATEWAY_ERR_IO;
    (void)vfs_close(&f);
    return rc;
}

/* ============================== 生命周期 ============================== */

int gateway_init(const char *dir)
{
    gateway_master_reset();
    gateway_model_reset();
    str_copy(s_dir, sizeof(s_dir),
             (dir != NULL && dir[0] != '\0') ? dir : GATEWAY_DEFAULT_DIR);
    s_report_period_ms = GATEWAY_DEFAULT_REPORT;
    s_report_max_points = GATEWAY_REPORT_MAX_POINTS;
    s_loaded = false;
    s_inited = true;

    gateway_uplink_attach();
    return GATEWAY_OK;
}

/* 连接表：顶层数组，每个元素是一条连接 */
static int links_from_var(const var_t *arr)
{
    uint32_t i;
    int rc = GATEWAY_OK;

    gateway_master_reset();                /* 重新加载：先释放旧主站/设备/模型 */
    gateway_model_reset();

    for (i = 0U; i < var_array_size(arr); i++) {
        if (gateway_master_add(var_array_get(arr, i)) == NULL) {
            rc = GATEWAY_ERR_LIMIT;
            break;
        }
    }
    return rc;
}

/* 设备表：顶层数组，每个元素是一台设备 */
static int devices_from_var(const var_t *arr)
{
    uint32_t i;
    int rc = GATEWAY_OK;

    for (i = 0U; i < var_array_size(arr); i++) {
        const var_t *it = var_array_get(arr, i);
        const var_t *lv = var_object_get(it, "link_id");
        const char *link_id =
            (lv != NULL && lv->type == VAR_STRING) ? lv->value.s : NULL;
        gateway_master_t *m =
            (link_id != NULL) ? gateway_master_find(link_id) : NULL;

        if (m == NULL) {
            m = gateway_master_at(0U);     /* 未指定链路：挂第一个主站 */
        }
        if (m == NULL || gateway_dev_add(m, it) == NULL) {
            rc = GATEWAY_ERR_LIMIT;
            break;
        }
    }
    return rc;
}

/* 解析 links.json 文本：顶层数组，每个元素是一条连接 */
int gateway_load_links_json(const char *json, uint32_t len)
{
    char *sb;
    var_t root;
    int rc;

    if (json == NULL || len == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_IO;
    }
    if (!var_from_json_ex(json, &root, sb, GATEWAY_JSON_MAX)) {
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    rc = links_from_var(&root);
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}

/* 读取 links.json 文件（统一走 var_json_file） */
int gateway_load_links_file(const char *path)
{
    char *sb;
    var_t root;
    int rc;

    if (path == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_IO;
    }
    if (!var_from_json_file(path, &root, sb, GATEWAY_JSON_MAX)) {
        ros_mem_free(sb);
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    rc = links_from_var(&root);
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}

/* 解析 devices.json 文本：顶层数组，每个元素是一台设备 */
int gateway_load_devices_json(const char *json, uint32_t len)
{
    char *sb;
    var_t root;
    int rc;

    if (json == NULL || len == 0U) {
        return GATEWAY_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_IO;
    }
    if (!var_from_json_ex(json, &root, sb, GATEWAY_JSON_MAX)) {
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    rc = devices_from_var(&root);
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}

/* 读取 devices.json 文件（统一走 var_json_file） */
int gateway_load_devices_file(const char *path)
{
    char *sb;
    var_t root;
    int rc;

    if (path == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    sb = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (sb == NULL) {
        return GATEWAY_ERR_IO;
    }
    if (!var_from_json_file(path, &root, sb, GATEWAY_JSON_MAX)) {
        ros_mem_free(sb);
        return GATEWAY_ERR_IO;
    }
    if (root.type != VAR_ARRAY) {
        var_free(&root);
        ros_mem_free(sb);
        return GATEWAY_ERR_JSON;
    }
    rc = devices_from_var(&root);
    var_free(&root);
    ros_mem_free(sb);
    return rc;
}

int gateway_load_model_json(const char *product_id, const char *json,
                            uint32_t len, const char *dev_id)
{
    gateway_model_t *m;
    gateway_dev_t *dev;

    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    m = gateway_model_load(product_id, json, len);
    if (m == NULL) {
        return GATEWAY_ERR_JSON;
    }
    dev = gateway_dev_find(dev_id);
    if (dev == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    return gateway_dev_bind(dev, m);
}

/* 从文件加载物模型并绑定设备（走 var_json_file） */
int gateway_load_model_file(const char *product_id, const char *path,
                            const char *dev_id)
{
    gateway_model_t *m;
    gateway_dev_t *dev;

    if (product_id == NULL || path == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    m = gateway_model_load_file(product_id, path);
    if (m == NULL) {
        return GATEWAY_ERR_MODEL;
    }
    dev = gateway_dev_find(dev_id);
    if (dev == NULL) {
        return GATEWAY_ERR_NODEV;
    }
    return gateway_dev_bind(dev, m);
}

/* 读取设备对应的物模型文件（已存在则直接复用） */
static int load_model_for(gateway_dev_t *dev)
{
    gateway_model_t *m;
    char path[GATEWAY_PATH_MAX];

    m = gateway_model_find(dev->product_id);
    if (m != NULL) {
        return gateway_dev_bind(dev, m);   /* 同产品：直接共用 */
    }

    (void)str_printf(path, sizeof(path), "%s/%s.json", s_dir, dev->product_id);
    m = gateway_model_load_file(dev->product_id, path);
    if (m == NULL) {
        return GATEWAY_ERR_MODEL;
    }
    return gateway_dev_bind(dev, m);
}

/* 从 MFS 依次加载 links.json / devices.json / {product_id}.json */
int gateway_load(void)
{
    char path[GATEWAY_PATH_MAX];
    int rc;
    uint32_t i;
    bool model_missing = false;

    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    /* 1) 连接表 */
    (void)str_printf(path, sizeof(path), "%s/links.json", s_dir);
    rc = gateway_load_links_file(path);
    if (rc != GATEWAY_OK) {
        return rc;
    }

    /* 2) 设备表 */
    (void)str_printf(path, sizeof(path), "%s/devices.json", s_dir);
    rc = gateway_load_devices_file(path);
    if (rc != GATEWAY_OK) {
        return rc;
    }

    /* 3) 物模型：按 product_id 逐台绑定（同产品共用一份） */
    for (i = 0U; i < gateway_master_count(); i++) {
        gateway_master_t *m = gateway_master_at(i);
        uint32_t k;

        if (m == NULL) {
            continue;
        }
        for (k = 0U; k < vec_size(&m->devs); k++) {
            gateway_dev_t *dev = (gateway_dev_t *)vec_at(&m->devs, k);

            if (dev == NULL || dev->product_id[0] == '\0') {
                continue;
            }
            if (load_model_for(dev) != GATEWAY_OK) {
                model_missing = true;
            }
        }
    }
    /* 设备表与物模型已就位：标记为已加载（模型缺失也允许继续） */
    s_loaded = true;
    return model_missing ? GATEWAY_ERR_MODEL : GATEWAY_OK;
}

/* ============================== 示例数据 ============================== */

/* links.json：连接表（顶层数组） */
static const char S_SAMPLE_LINKS[] =
    "[\n"
    "  {\"id\":\"tcp-1\",\"type\":\"tcp\",\"host\":\"127.0.0.1\","
    "\"port\":15020,\"timeout_ms\":800},\n"
    "  {\"id\":\"rtu-1\",\"type\":\"serial\",\"uart\":\"uart2\","
    "\"baud\":9600,\"data_bits\":8,\"parity\":\"N\",\"stop_bits\":1,"
    "\"timeout_ms\":500}\n"
    "]\n";

/* devices.json：设备表（顶层数组） */
static const char S_SAMPLE_DEVICES[] =
    "[\n"
    "  {\"id\":\"meter-1\",\"sn\":\"SN0001\",\"name\":\"演示电表1\","
    "\"product_id\":\"demo-meter\",\"link_id\":\"tcp-1\","
    "\"address\":\"1\",\"period_ms\":2000},\n"
    "  {\"id\":\"meter-2\",\"sn\":\"SN0002\",\"name\":\"演示电表2\","
    "\"product_id\":\"demo-meter\",\"link_id\":\"tcp-1\","
    "\"address\":\"2\",\"period_ms\":3000}\n"
    "]\n";

/* demo-meter.json：物模型（故意不写 pollers，验证自动生成） */
static const char S_SAMPLE_MODEL[] =
    "{\n"
    "  \"protocol\": \"modbus\",\n"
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

int gateway_write_sample(void)
{
    char path[GATEWAY_PATH_MAX];
    int rc;

    if (!s_inited) {
        (void)gateway_init(NULL);
    }
    (void)vfs_mkdir(s_dir);

    (void)str_printf(path, sizeof(path), "%s/links.json", s_dir);
    rc = write_file(path, S_SAMPLE_LINKS,
                    (uint32_t)(sizeof(S_SAMPLE_LINKS) - 1U));
    if (rc != GATEWAY_OK) {
        return rc;
    }

    (void)str_printf(path, sizeof(path), "%s/devices.json", s_dir);
    rc = write_file(path, S_SAMPLE_DEVICES,
                    (uint32_t)(sizeof(S_SAMPLE_DEVICES) - 1U));
    if (rc != GATEWAY_OK) {
        return rc;
    }

    (void)str_printf(path, sizeof(path), "%s/demo-meter.json", s_dir);
    return write_file(path, S_SAMPLE_MODEL,
                      (uint32_t)(sizeof(S_SAMPLE_MODEL) - 1U));
}

/* ============================== 启停 ============================== */

int gateway_start(void)
{
    int rc;

    if (!s_loaded) {
        rc = gateway_load();
        if (rc != GATEWAY_OK && rc != GATEWAY_ERR_MODEL) {
            return rc;
        }
    }
    if (gateway_master_open_all() != GATEWAY_OK) {
        return GATEWAY_ERR_BUS;
    }
    gateway_uplink_attach();
    return gateway_poll_task_start();
}

void gateway_stop(void)
{
    gateway_poll_task_stop();
    gateway_master_close_all();
}

int gateway_task_start(void)
{
    return gateway_start();
}

void gateway_task_stop(void)
{
    gateway_stop();
}

/* ============================== 便捷封装 ============================== */

int gateway_poll_once(const char *dev_id)
{
    return gateway_poll_run(dev_id);
}

int gateway_report(bool force)
{
    return gateway_uplink_report(force);
}

void gateway_mark_dirty(const char *dev_id, bool force)
{
    gateway_poll_mark_dirty(dev_id, force);
}

const gateway_dev_t *gateway_find_dev(const char *id)
{
    return gateway_dev_find(id);
}

uint8_t gateway_online_count(void)
{
    return gateway_dev_online_count();
}

int gateway_status(char *buf, uint32_t cap)
{
    return gateway_poll_status(buf, cap);
}
