/*
 * config.c - 配置存储（单例，存储后端由应用注入）
 *
 * 本层只维护配置类型注册表并按 key 查找；具体编码与落盘全部由
 * 后端回调完成：
 *   save   -> ops.set(item, data)：应用自行 flatten / JSON 序列化后存储；
 *   load   -> ops.get(item)：应用读出并还原结构体；
 *   exists -> ops.exists；delete -> ops.delete。
 *
 * 上下文只保留一份（config_init 注入回调），本层不再加锁。
 */

#include "config.h"

#include "vec.h"

#include <stddef.h>
#include <string.h>

/*
 * 已注册的配置类型表（CFG_REGISTER 登记，进程内单份）。
 * 元素类型为 const config_item_t *，按需扩容，数量不设上限。
 */
static vec_t s_items;
static bool s_items_ready;

/* 首次注册时初始化 vec；失败返回 -1 */
static int config_items_init(void)
{
    if (s_items_ready) {
        return 0;
    }
    if (vec_init(&s_items, sizeof(const config_item_t *), 0U) != 0) {
        return -1;
    }
    s_items_ready = true;
    return 0;
}

/* 取下标元素（内部使用，调用方保证已初始化且越界检查） */
static const config_item_t *config_item_get(uint32_t index)
{
    const config_item_t **slot = (const config_item_t **)vec_at(&s_items,
                                                                index);

    return (slot != NULL) ? *slot : NULL;
}

static struct {
    config_ops_t ops;
    uint8_t ready;
} s_cfg;

static int config_ready(void)
{
    return (s_cfg.ready != 0U &&
            s_cfg.ops.set != NULL && s_cfg.ops.get != NULL &&
            s_cfg.ops.exists != NULL && s_cfg.ops.delete != NULL) ? 1 : 0;
}

/* 后端返回码归一：已知 CONFIG_* 原样返回，其余统一为 IO 错误 */
static int config_result(int rc)
{
    if (rc == CONFIG_OK || rc == CONFIG_NONE ||
        rc == CONFIG_ERR_PARAM || rc == CONFIG_ERR_SIZE) {
        return rc;
    }
    return CONFIG_ERR_IO;
}

/* 按 id 查找已注册配置项（定义见文件后部） */
static const config_item_t *config_item_by_id(const char *key);

int config_init(const config_ops_t *ops)
{
    if (ops == NULL || ops->set == NULL || ops->get == NULL ||
        ops->exists == NULL || ops->delete == NULL) {
        return CONFIG_ERR_PARAM;
    }

    s_cfg.ops = *ops;
    s_cfg.ready = 1U;

    return CONFIG_OK;
}

int config_check(const char *key)
{
    const config_item_t *item;

    if (config_ready() == 0 || key == NULL) {
        return CONFIG_ERR_PARAM;
    }
    item = config_item_by_id(key);      /* 前置声明，定义见下方 */
    if (item == NULL) {
        return CONFIG_ERR_PARAM;
    }

    switch (s_cfg.ops.exists(item)) {
    case 1:
        return CONFIG_OK;
    case 0:
        return CONFIG_NONE;
    default:
        return CONFIG_ERR_IO;
    }
}

/* ============================ 配置类型注册 ============================ */

int config_register(const config_item_t *item)
{
    uint32_t i;
    uint32_t n;

    if (item == NULL || item->id == NULL || item->name == NULL ||
        item->to_json_stream == NULL || item->from_json_stream == NULL ||
        item->size == 0U) {
        return CONFIG_ERR_PARAM;
    }
    if (config_items_init() != 0) {
        return CONFIG_ERR_SIZE;             /* 内存不足 */
    }
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const config_item_t *it = config_item_get(i);

        if (it == item) {
            return CONFIG_OK;               /* 同一项重复注册 */
        }
        if (strcmp(it->id, item->id) == 0 ||
            strcmp(it->name, item->name) == 0) {
            return CONFIG_ERR_PARAM;        /* id 或名称冲突 */
        }
    }
    if (vec_push(&s_items, &item) != 0) {
        return CONFIG_ERR_SIZE;             /* 扩容失败 */
    }
    return CONFIG_OK;
}

const config_item_t *config_find(const char *name)
{
    uint32_t i;
    uint32_t n;

    if (name == NULL || !s_items_ready) {
        return NULL;
    }
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const config_item_t *it = config_item_get(i);

        if (it != NULL && strcmp(it->name, name) == 0) {
            return it;
        }
    }
    return NULL;
}

uint32_t config_item_count(void)
{
    return s_items_ready ? vec_size(&s_items) : 0U;
}

const config_item_t *config_item_at(uint32_t index)
{
    return s_items_ready ? config_item_get(index) : NULL;
}

/* ============================ 按键读写 ============================ */

/* 按字符串键查找已注册配置项 */
static const config_item_t *config_item_by_id(const char *key)
{
    uint32_t i;
    uint32_t n;

    if (key == NULL || !s_items_ready) {
        return NULL;
    }
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const config_item_t *it = config_item_get(i);

        if (it != NULL && strcmp(it->id, key) == 0) {
            return it;
        }
    }
    return NULL;
}

/* 已注册项：交给后端编码后读取，返回 ros_mem 结构体 */
void *config_load(const char *key)
{
    const config_item_t *item;

    if (config_ready() == 0 || key == NULL) {
        return NULL;
    }
    item = config_item_by_id(key);
    if (item == NULL) {
        return NULL;
    }
    return s_cfg.ops.get(item);
}

/* 已注册项：交给后端编码后写入 */
int config_save(const char *key, const void *data, uint32_t size)
{
    const config_item_t *item;

    if (config_ready() == 0 || key == NULL || data == NULL || size == 0U) {
        return CONFIG_ERR_PARAM;
    }
    item = config_item_by_id(key);
    if (item == NULL) {
        return CONFIG_ERR_PARAM;
    }
    if (size != item->size) {
        return CONFIG_ERR_SIZE;
    }
    return config_result(s_cfg.ops.set(item, data));
}

int config_delete(const char *key)
{
    const config_item_t *item;

    if (config_ready() == 0 || key == NULL) {
        return CONFIG_ERR_PARAM;
    }
    item = config_item_by_id(key);
    if (item == NULL) {
        return CONFIG_ERR_PARAM;
    }
    return (s_cfg.ops.delete(item) == CONFIG_OK) ? CONFIG_OK : CONFIG_ERR_IO;
}
