/*
 * app_config.c - STM32F407VET6 配置持久化（内部 Flash KV）
 *
 * 本文件只提供存储后端与配置类型注册，结构对齐 apps/shell/app_config.c：
 *   - set/get 回调使用 config_item_t 的 flatten/unflatten，把结构体
 *     以二进制记录写入 src/fkv 的 boot_kv 双区日志；
 *   - 应用通过 cfg 命令或 config_load/config_save 按键读写。
 */

#include "app_config.h"

#include "boot_kv.h"
#include "config.h"
#include "fkv.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "ros_mem.h"

#include <string.h>

/* ============================== 存储后端（fkv） ============================== */

/* 类型化写入：flatten 成连续字节后存 fkv */
static int kv_set(const config_item_t *item, const void *data)
{
    uint8_t buf[BOOT_KV_MAX_VALUE];
    int n;
    int rc;

    if (item == NULL || data == NULL || item->flatten == NULL) {
        return CONFIG_ERR_PARAM;
    }
    n = item->flatten(data, buf, (uint32_t)sizeof(buf));
    if (n < 0) {
        return CONFIG_ERR_SIZE;
    }
    rc = fkv_put(boot_kv(), item->id, buf, (uint32_t)n);
    if (rc == FKV_OK) {
        return CONFIG_OK;
    }
    return (rc == FKV_ERR_INVAL) ? CONFIG_ERR_SIZE : CONFIG_ERR_IO;
}

/* 类型化读取：fkv 取原始字节后 unflatten，返回 ros_mem 结构体 */
static void *kv_get(const config_item_t *item)
{
    uint8_t buf[BOOT_KV_MAX_VALUE];
    uint32_t len = 0U;
    void *out;
    int rc;

    if (item == NULL || item->unflatten == NULL) {
        return NULL;
    }
    rc = fkv_get(boot_kv(), item->id, buf, (uint32_t)sizeof(buf), &len);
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
static int kv_exists(const config_item_t *item)
{
    return (item != NULL) ? fkv_exists(boot_kv(), item->id) : 0;
}

/* 删除；不存在也算成功 */
static int kv_delete(const config_item_t *item)
{
    int rc;

    if (item == NULL) {
        return CONFIG_ERR_PARAM;
    }
    rc = fkv_del(boot_kv(), item->id);

    return (rc == FKV_OK || rc == FKV_ERR_NOENT) ? CONFIG_OK : CONFIG_ERR_IO;
}

static const config_ops_t s_store_ops = {
    .set = kv_set,
    .get = kv_get,
    .exists = kv_exists,
    .delete = kv_delete
};

int app_config_init(void)
{
    if (boot_kv_init() != 0) {
        return -1;
    }

    /* 绑定 fkv 后端：后续 config_* 读写落到 boot_kv */
    (void)config_init(&s_store_ops);

    /* 注册配置类型：寄存器地址在此直接指定 */
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);

    return 0;
}
