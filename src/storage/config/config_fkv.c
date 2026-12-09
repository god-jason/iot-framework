/*
 * config_fkv.c - src/storage/config 的 fkv 存储后端
 *
 * set：flatten 结构体后写入 fkv；get：读取原始字节并 unflatten 到
 * ros_mem 结构体；exists/delete 直接映射到 fkv。
 */

#include "config_fkv.h"

#include "config.h"
#include "ros_mem.h"

#include <string.h>

static fkv_t *s_kv;

/* 类型化写入：flatten 成连续字节后存 fkv */
static int fkv_store_set(const config_item_t *item, const void *data)
{
    uint8_t buf[CONFIG_FKV_MAX_VALUE];
    int n;
    int rc;

    if (s_kv == NULL || item == NULL || data == NULL ||
        item->flatten == NULL) {
        return CONFIG_ERR_PARAM;
    }
    n = item->flatten(data, buf, (uint32_t)sizeof(buf));
    if (n < 0) {
        return CONFIG_ERR_SIZE;
    }
    rc = fkv_put(s_kv, item->id, buf, (uint32_t)n);
    if (rc == FKV_OK) {
        return CONFIG_OK;
    }
    return (rc == FKV_ERR_INVAL) ? CONFIG_ERR_SIZE : CONFIG_ERR_IO;
}

/* 类型化读取：fkv 取原始字节后 unflatten，返回 ros_mem 结构体 */
static void *fkv_store_get(const config_item_t *item)
{
    uint8_t buf[CONFIG_FKV_MAX_VALUE];
    uint32_t len = 0U;
    void *out;
    int rc;

    if (s_kv == NULL || item == NULL || item->unflatten == NULL) {
        return NULL;
    }
    rc = fkv_get(s_kv, item->id, buf, (uint32_t)sizeof(buf), &len);
    if (rc != FKV_OK) {
        return NULL;
    }
    out = ros_mem_malloc(item->size);
    if (out == NULL) {
        return NULL;
    }
    memset(out, 0, item->size);
    if (item->unflatten(out, buf, len) < 0) {
        ros_mem_free(out);
        return NULL;
    }
    return out;
}

/* 1=存在，0=不存在 */
static int fkv_store_exists(const config_item_t *item)
{
    return (s_kv != NULL && item != NULL) ? fkv_exists(s_kv, item->id) : 0;
}

/* 删除；不存在也算成功 */
static int fkv_store_delete(const config_item_t *item)
{
    int rc;

    if (s_kv == NULL || item == NULL) {
        return CONFIG_ERR_PARAM;
    }
    rc = fkv_del(s_kv, item->id);

    return (rc == FKV_OK || rc == FKV_ERR_NOENT) ? CONFIG_OK : CONFIG_ERR_IO;
}

static const config_ops_t s_store_ops = {
    .set = fkv_store_set,
    .get = fkv_store_get,
    .exists = fkv_store_exists,
    .delete = fkv_store_delete
};

int config_fkv_init(fkv_t *kv)
{
    if (kv == NULL) {
        return -1;
    }
    s_kv = kv;
    return (config_init(&s_store_ops) == CONFIG_OK) ? 0 : -1;
}
