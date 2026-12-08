/*
 * gateway_load.c - 网关配置加载（链路 / 物模型 / 设备）
 *
 * 本文件维护解析出的链路表与物模型池（堆分配，注册到 thing 全局表）。
 * 字节流与主站创建在 gateway.c：通过 gateway_load_link_count/at 遍历链路。
 */

#include "gateway_load.h"
#include "gateway.h"

#include "config.h"
#include "ros.h"
#include "strings.h"

#ifdef FS_ENABLE
#include "file_stream.h"
#endif

#include <string.h>

/* ============================== 已加载数据 ============================== */

/* 解析出的链路（link_t） */
static links_t s_links;

/* 解析出的设备（device_t） */
static devices_t s_devices;

/* ============================== 链路加载 ============================== */

#ifdef FS_ENABLE
/* dir + "/" + name；dir 为空或以 '/' 结尾时不重复加分隔符 */
static void gw_path_join(char *out, uint32_t cap, const char *dir,
                         const char *name)
{
    if (dir == NULL || dir[0] == '\0') {
        (void)str_printf(out, cap, "/%s", name);
    } else if (dir[strlen(dir) - 1U] == '/') {
        (void)str_printf(out, cap, "%s%s", dir, name);
    } else {
        (void)str_printf(out, cap, "%s/%s", dir, name);
    }
}
#endif

int gateway_load_link_json(const char *dir)
{
#ifdef FS_ENABLE
    char path[GATEWAY_PATH_MAX];
    file_stream_t fs;
    bool ok;

    if (dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gateway_load_reset();
    (void)gw_path_join(path, sizeof(path), dir, "links.json");
    if (file_stream_open_read(&fs, path) != 0) {
        return GATEWAY_ERR_IO;
    }
    ok = STRUCT_FROM_JSON_STREAM(links_t, &s_links, &fs.base);
    file_stream_close(&fs);
    if (!ok) {
        gateway_load_reset();
        return GATEWAY_ERR_JSON;
    }
    return GATEWAY_OK;
#else
    (void)dir;
    return GATEWAY_ERR_PARAM;
#endif
}

int gateway_load_link_config(void)
{
    links_t *cfg = (links_t *)config_load(GATEWAY_CFG_KEY_LINKS);
    uint32_t i;

    if (cfg == NULL) {
        return GATEWAY_ERR_IO;
    }
    gateway_load_reset();
    s_links = *cfg;                 /* 接管 vec 所有权 */
    memset(cfg, 0, sizeof(*cfg));
    ros_mem_free(cfg);

    for (i = 0U; i < vec_size(&s_links.links); i++) {
        const link_t *l = (const link_t *)vec_at(&s_links.links, i);

        if (l == NULL || l->id[0] == '\0') {
            gateway_load_reset();
            return GATEWAY_ERR_JSON;
        }
    }
    return GATEWAY_OK;
}

/* ============================== 物模型加载 ============================== */

/* 物模型配置项：每个 pid 一个，寄存器地址从 0xF000 起每 0x100 一个 */
#define GATEWAY_MODEL_CFG_ADDR_BASE 0xF000U
#define GATEWAY_MODEL_CFG_ADDR_STEP 0x0100U

static config_item_t s_model_items[GATEWAY_MAX_DEVICES];
static char          s_model_keys[GATEWAY_MAX_DEVICES][GATEWAY_ID_MAX];
static uint8_t       s_model_item_n;

static int gw_model_register_new(thing_model_t *m)
{
    if (m == NULL || thing_model_count() >= GATEWAY_MAX_DEVICES) {
        return GATEWAY_ERR_LIMIT;
    }
    return (thing_model_register(m) == 0) ? GATEWAY_OK : GATEWAY_ERR_LIMIT;
}

/* 按 pid 注册物模型配置项（key/name 均为 pid）；已注册则直接返回 */
static int gw_model_cfg_register(const char *pid)
{
    config_item_t *item;
    uint8_t i;

    if (config_find(pid) != NULL) {
        return 0;
    }
    if (s_model_item_n >= GATEWAY_MAX_DEVICES) {
        return -1;
    }
    i = s_model_item_n++;
    str_copy(s_model_keys[i], sizeof(s_model_keys[i]), pid);
    item = &s_model_items[i];
    item->id = s_model_keys[i];
    item->name = s_model_keys[i];
    item->register_address = (uint16_t)(GATEWAY_MODEL_CFG_ADDR_BASE +
                                        (uint32_t)i * GATEWAY_MODEL_CFG_ADDR_STEP);
    item->size = (uint16_t)sizeof(thing_model_t);
    item->to_json_stream = thing_model_t_to_json_stream;
    item->from_json_stream = thing_model_t_from_json_stream;
    item->flatten = thing_model_t_flatten;
    item->unflatten = thing_model_t_unflatten;

    return (config_register(item) == CONFIG_OK) ? 0 : -1;
}

void gateway_load_models_free(void)
{
    thing_model_free_all();
}

int gateway_load_model_json(const char *dir, const char *pid)
{
#ifdef FS_ENABLE
    char path[GATEWAY_PATH_MAX];
    char name[GATEWAY_ID_MAX + 8U];
    thing_model_t *m;

    if (dir == NULL || pid == NULL || pid[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    if (thing_model_find(pid) != NULL) {
        return GATEWAY_OK;
    }
    m = (thing_model_t *)ros_mem_calloc(1U, sizeof(*m));
    if (m == NULL) {
        return GATEWAY_ERR_LIMIT;
    }
    (void)str_printf(name, sizeof(name), "%s.json", pid);
    gw_path_join(path, sizeof(path), dir, name);
    if (thing_model_from_json_file(m, pid, path) != 0) {
        ros_mem_free(m);
        return GATEWAY_OK;          /* 模型缺失：设备保留，暂不取值 */
    }
    if (gw_model_register_new(m) != GATEWAY_OK) {
        STRUCT_FREE(thing_model_t, m);
        ros_mem_free(m);
        return GATEWAY_ERR_LIMIT;
    }
    return GATEWAY_OK;
#else
    (void)dir;
    (void)pid;
    return GATEWAY_ERR_PARAM;
#endif
}

int gateway_load_model_config(const char *pid)
{
    thing_model_t *m;
    int rc;

    if (pid == NULL || pid[0] == '\0') {
        return GATEWAY_ERR_PARAM;
    }
    if (thing_model_find(pid) != NULL) {
        return GATEWAY_OK;
    }
    if (gw_model_cfg_register(pid) != 0) {
        return GATEWAY_OK;          /* 注册失败：设备保留，暂不取值 */
    }
    m = (thing_model_t *)config_load(pid);
    if (m == NULL) {
        return GATEWAY_OK;          /* 无模型配置：设备保留 */
    }
    rc = gw_model_register_new(m);
    if (rc != GATEWAY_OK) {
        STRUCT_FREE(thing_model_t, m);
        ros_mem_free(m);
    }
    return rc;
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
    (void)gateway_load_model(dev->product_id);   /* 缺模型不阻断挂载 */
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

static void gw_devices_free(void)
{
    STRUCT_FREE(devices_t, &s_devices);
    memset(&s_devices, 0, sizeof(s_devices));
}

/* 把 s_devices 中的设备逐个挂到主站（attach 会复制 device_t） */
static int gw_devices_attach_all(void)
{
    uint32_t i;
    int rc;

    for (i = 0U; i < vec_size(&s_devices.devices); i++) {
        const device_t *dev = (const device_t *)vec_at(&s_devices.devices, i);

        if (dev == NULL || dev->id[0] == '\0') {
            return GATEWAY_ERR_JSON;
        }
        rc = gw_device_attach_one(dev, NULL);
        if (rc != GATEWAY_OK) {
            return rc;
        }
    }
    return GATEWAY_OK;
}

int gateway_load_devices_json(const char *dir)
{
#ifdef FS_ENABLE
    char path[GATEWAY_PATH_MAX];
    file_stream_t fs;
    bool ok;
    int rc;

    if (dir == NULL) {
        return GATEWAY_ERR_PARAM;
    }
    gw_devices_free();
    (void)gw_path_join(path, sizeof(path), dir, "devices.json");
    if (file_stream_open_read(&fs, path) != 0) {
        return GATEWAY_ERR_IO;
    }
    ok = STRUCT_FROM_JSON_STREAM(devices_t, &s_devices, &fs.base);
    file_stream_close(&fs);
    if (!ok) {
        gw_devices_free();
        return GATEWAY_ERR_JSON;
    }
    rc = gw_devices_attach_all();
    gw_devices_free();
    return rc;
#else
    (void)dir;
    return GATEWAY_ERR_PARAM;
#endif
}

int gateway_load_devices_config(void)
{
    devices_t *cfg = (devices_t *)config_load(GATEWAY_CFG_KEY_DEVICES);
    int rc;

    if (cfg == NULL) {
        return GATEWAY_ERR_IO;
    }
    gw_devices_free();
    s_devices = *cfg;               /* 接管 vec 所有权 */
    memset(cfg, 0, sizeof(*cfg));
    ros_mem_free(cfg);

    rc = gw_devices_attach_all();
    gw_devices_free();
    return rc;
}

/* ============================== 已加载数据访问 ============================== */

uint32_t gateway_load_link_count(void)
{
    return vec_size(&s_links.links);
}

const link_t *gateway_load_link_at(uint32_t index)
{
    return (const link_t *)vec_at(&s_links.links, index);
}

void gateway_load_reset(void)
{
    STRUCT_FREE(links_t, &s_links);
    memset(&s_links, 0, sizeof(s_links));
}
