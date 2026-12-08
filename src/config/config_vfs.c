/*
 * config_vfs.c - src/config 的 VFS JSON 存储后端
 *
 * set：结构体经 to_json_stream 写成 "<dir>/<key>.json"；
 * get：读取 JSON 文件并通过 from_json_stream 还原为 ros_mem 结构体；
 * exists/delete 直接使用 vfs_exists / vfs_unlink。
 */

#include "config_vfs.h"

#ifdef FS_ENABLE

#include "config.h"
#include "file_stream.h"
#include "ros_mem.h"
#include "strings.h"
#include "vfs.h"

#include <stdbool.h>
#include <string.h>

#define CONFIG_VFS_DIR_MAX      32U
#define CONFIG_VFS_PATH_MAX     64U

static char s_dir[CONFIG_VFS_DIR_MAX] = "/cfg";

/* 键 -> "<dir>/<key>.json"；成功返回 0 */
static int cfg_path(const char *key, char *buf, uint32_t cap)
{
    const char *sep;

    if (key == NULL || key[0] == '\0' || buf == NULL || cap == 0U) {
        return -1;
    }
    sep = (s_dir[0] != '\0' && s_dir[strlen(s_dir) - 1U] == '/') ? "" : "/";
    if ((uint32_t)str_printf(buf, cap, "%s%s%s.json", s_dir, sep, key) >= cap) {
        return -1;
    }
    return 0;
}

/* 确保配置目录存在 */
static void cfg_dir_ensure(void)
{
    if (vfs_exists(s_dir) != 1) {
        (void)vfs_mkdir(s_dir);             /* 已存在时忽略错误 */
    }
}

/* 类型化写入：结构体 -> JSON 文件流 */
static int vfs_store_set(const config_item_t *item, const void *data)
{
    char path[CONFIG_VFS_PATH_MAX];
    file_stream_t fs;
    int rc;

    if (item == NULL || data == NULL || item->to_json_stream == NULL ||
        cfg_path(item->id, path, sizeof(path)) != 0) {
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

/* 类型化读取：JSON 文件流 -> ros_mem 结构体 */
static void *vfs_store_get(const config_item_t *item)
{
    char path[CONFIG_VFS_PATH_MAX];
    file_stream_t fs;
    void *out;
    bool ok;

    if (item == NULL || item->from_json_stream == NULL ||
        cfg_path(item->id, path, sizeof(path)) != 0) {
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
static int vfs_store_exists(const config_item_t *item)
{
    char path[CONFIG_VFS_PATH_MAX];

    if (item == NULL ||
        cfg_path(item->id, path, sizeof(path)) != 0) {
        return 0;
    }
    return vfs_exists(path);
}

/* 删除；不存在也算成功 */
static int vfs_store_delete(const config_item_t *item)
{
    char path[CONFIG_VFS_PATH_MAX];
    int rc;

    if (item == NULL ||
        cfg_path(item->id, path, sizeof(path)) != 0) {
        return CONFIG_ERR_PARAM;
    }
    rc = vfs_unlink(path);
    return (rc == FS_OK || rc == FS_ERR_NOENT) ? CONFIG_OK : CONFIG_ERR_IO;
}

static const config_ops_t s_store_ops = {
    .set = vfs_store_set,
    .get = vfs_store_get,
    .exists = vfs_store_exists,
    .delete = vfs_store_delete
};

int config_vfs_init(const char *dir)
{
    if (dir == NULL || dir[0] == '\0') {
        dir = "/cfg";
    }
    if ((uint32_t)str_printf(s_dir, sizeof(s_dir), "%s", dir) >=
        (uint32_t)sizeof(s_dir)) {
        return -1;
    }
    cfg_dir_ensure();
    return (config_init(&s_store_ops) == CONFIG_OK) ? 0 : -1;
}

#else /* !FS_ENABLE */

int config_vfs_init(const char *dir)
{
    (void)dir;
    return -1;                              /* 未启用文件系统 */
}

#endif /* FS_ENABLE */
