/*
 * app_config.c - PC Shell 配置持久化（VFS JSON 文件）
 *
 * 本文件只提供存储后端与配置类型注册：
 *   - set/get 回调直接使用 config_item_t 的 JSON 流函数，
 *     把结构体写成 "/cfg/<key>.json"（VFS 根由 app_fs_init 挂载）；
 *   - 应用通过 cfg 命令或 config_load/config_save 按键读写。
 */

#include "app_config.h"

#include "config.h"
#include "file_stream.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "ros_mem.h"
#include "strings.h"
#include "vfs.h"

#include <string.h>

#define APP_CFG_DIR     "/cfg"
#define APP_CFG_PATHMAX 64U

/* ============================== 存储后端（VFS） ============================== */

/* 键 -> VFS 路径 "/cfg/<key><ext>"；成功返回 0 */
static int cfg_path(const char *key, const char *ext, char *buf, uint32_t cap)
{
    if (key == NULL || key[0] == '\0' || ext == NULL ||
        buf == NULL || cap == 0U) {
        return -1;
    }
    if ((uint32_t)str_printf(buf, cap, APP_CFG_DIR "/%s%s", key, ext) >= cap) {
        return -1;
    }
    return 0;
}

/* 确保配置目录存在 */
static void cfg_dir_ensure(void)
{
    if (vfs_exists(APP_CFG_DIR) != 1) {
        (void)vfs_mkdir(APP_CFG_DIR);       /* 已存在时忽略错误 */
    }
}

/* 类型化写入：结构体 -> JSON 文件流 */
static int cfg_store_set(const config_item_t *item, const void *data)
{
    char path[APP_CFG_PATHMAX];
    file_stream_t fs;
    int rc;

    if (item == NULL || data == NULL || item->to_json_stream == NULL ||
        cfg_path(item->id, ".json", path, sizeof(path)) != 0) {
        return CONFIG_ERR_PARAM;
    }
    cfg_dir_ensure();
    if (file_stream_open_write(&fs, path) != 0) {
        return CONFIG_ERR_IO;
    }
    rc = item->to_json_stream(data, (stream_t *)&fs);
    file_stream_close(&fs);                 /* 关闭即提交 */
    return (rc == ST_OK) ? CONFIG_OK : CONFIG_ERR_IO;
}

/* 类型化读取：JSON 文件流 -> ros_mem 结构体（缺失字段由 from_json 填默认） */
static void *cfg_store_get(const config_item_t *item)
{
    char path[APP_CFG_PATHMAX];
    file_stream_t fs;
    void *out;
    bool ok;

    if (item == NULL || item->from_json_stream == NULL ||
        cfg_path(item->id, ".json", path, sizeof(path)) != 0) {
        return NULL;
    }
    if (vfs_exists(path) != 1) {
        return NULL;
    }
    out = ros_mem_malloc(item->size);
    if (out == NULL) {
        return NULL;
    }
    memset(out, 0, item->size);
    if (file_stream_open_read(&fs, path) != 0) {
        ros_mem_free(out);
        return NULL;
    }
    ok = item->from_json_stream(out, (stream_t *)&fs);
    file_stream_close(&fs);
    if (!ok) {
        ros_mem_free(out);
        return NULL;
    }
    return out;
}

/* 1=存在，0=不存在，负值=错误 */
static int cfg_store_exists(const config_item_t *item)
{
    char path[APP_CFG_PATHMAX];

    if (item == NULL ||
        cfg_path(item->id, ".json", path, sizeof(path)) != 0) {
        return 0;
    }
    return vfs_exists(path);
}

/* 删除；不存在也算成功 */
static int cfg_store_delete(const config_item_t *item)
{
    char path[APP_CFG_PATHMAX];
    int rc;

    if (item == NULL ||
        cfg_path(item->id, ".json", path, sizeof(path)) != 0) {
        return CONFIG_ERR_PARAM;
    }
    rc = vfs_unlink(path);
    return (rc == FS_OK || rc == FS_ERR_NOENT) ? CONFIG_OK : CONFIG_ERR_IO;
}

static const config_ops_t s_store_ops = {
    .set = cfg_store_set,
    .get = cfg_store_get,
    .exists = cfg_store_exists,
    .delete = cfg_store_delete
};

int app_config_init(void)
{
    /* 绑定 VFS 后端：后续 config_* 读写落到 /cfg/<key>.json */
    (void)config_init(&s_store_ops);

    /* 注册配置类型：寄存器地址在此直接指定 */
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);

    return 0;
}
