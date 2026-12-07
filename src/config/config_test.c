/*
 * config_test.c - 配置存储测试（注入式后端）
 *
 * 用 RAM 槽位模拟 KV 后端：类型化读写走 flatten/unflatten，
 * 覆盖参数检查、空存储、保存/读取、长度校验、重新初始化、删除与再写。
 */

#include "test.h"
#include "config.h"
#include "ros_mem.h"

#include <string.h>

#define T_MAX_VALUE 64U
#define T_KEY       "cfg1"
#define T_SLOTS     8U
#define T_KEY_MAX   16U

#define T_SAMPLE_FIELDS(X) \
    X(uint32, value, 0) \
    X(uint16, tag, 0) \
    X(uint16, pad, 0)
STRUCT_DEFINE(sample_t, T_SAMPLE_FIELDS)

/* ============================== RAM KV 后端 ============================== */

typedef struct {
    uint8_t  used;
    char     key[T_KEY_MAX];
    uint8_t  value[T_MAX_VALUE];
    uint32_t len;
} t_slot_t;

static t_slot_t s_slots[T_SLOTS];

static t_slot_t *slot_find(const char *key)
{
    uint32_t i;

    if (key == NULL) {
        return NULL;
    }
    for (i = 0U; i < T_SLOTS; i++) {
        if (s_slots[i].used != 0U && strcmp(s_slots[i].key, key) == 0) {
            return &s_slots[i];
        }
    }
    return NULL;
}

static t_slot_t *slot_alloc(const char *key)
{
    uint32_t i;

    if (key == NULL || strlen(key) >= T_KEY_MAX) {
        return NULL;
    }
    for (i = 0U; i < T_SLOTS; i++) {
        if (s_slots[i].used == 0U) {
            memset(&s_slots[i], 0, sizeof(s_slots[i]));
            s_slots[i].used = 1U;
            strncpy(s_slots[i].key, key, T_KEY_MAX - 1U);
            return &s_slots[i];
        }
    }
    return NULL;
}

/* 类型化写入：flatten 后存 */
static int t_set(const config_item_t *item, const void *data)
{
    t_slot_t *slot;
    int n;

    if (item == NULL || data == NULL || item->flatten == NULL) {
        return CONFIG_ERR_PARAM;
    }
    slot = slot_find(item->id);
    if (slot == NULL) {
        slot = slot_alloc(item->id);
    }
    if (slot == NULL) {
        return CONFIG_ERR_SIZE;             /* 槽位已满 */
    }
    n = item->flatten(data, slot->value, (uint32_t)sizeof(slot->value));
    if (n < 0) {
        return CONFIG_ERR_SIZE;
    }
    slot->len = (uint32_t)n;
    return CONFIG_OK;
}

/* 类型化读取：unflatten 还原到 ros_mem 结构体 */
static void *t_get(const config_item_t *item)
{
    t_slot_t *slot;
    void *out;

    if (item == NULL || item->unflatten == NULL) {
        return NULL;
    }
    slot = slot_find(item->id);
    if (slot == NULL) {
        return NULL;
    }
    out = ros_mem_malloc(item->size);
    if (out == NULL) {
        return NULL;
    }
    memset(out, 0, item->size);
    if (item->unflatten(out, slot->value, slot->len) < 0) {
        ros_mem_free(out);
        return NULL;
    }
    return out;
}

static int t_exists(const config_item_t *item)
{
    return (item != NULL && slot_find(item->id) != NULL) ? 1 : 0;
}

static int t_delete(const config_item_t *item)
{
    t_slot_t *slot = (item != NULL) ? slot_find(item->id) : NULL;

    if (slot != NULL) {
        slot->used = 0U;
    }
    return CONFIG_OK;                       /* 不存在也算成功 */
}

static const config_ops_t s_ops = {
    .set = t_set,
    .get = t_get,
    .exists = t_exists,
    .delete = t_delete
};

/* ============================== 辅助 ============================== */

static void store_reset(void)
{
    memset(s_slots, 0, sizeof(s_slots));
}

static int cfg_init(void)
{
    CFG_REGISTER(T_KEY, sample_t, 0U);
    return config_init(&s_ops);
}

static int save_value(uint32_t value)
{
    sample_t s;

    memset(&s, 0, sizeof(s));
    s.value = value;
    s.tag = (uint16_t)value;
    return config_save(T_KEY, &s, sizeof(s));
}

static int load_value(uint32_t *value)
{
    sample_t *s = (sample_t *)config_load(T_KEY);

    if (s == NULL) {
        return CONFIG_NONE;
    }
    *value = s->value;
    ros_mem_free(s);
    return CONFIG_OK;
}

void ut_config(void)
{
    uint32_t value = 0U;

    tf_begin("config/参数与空存储");
    store_reset();
    TF_CHECK_INT(config_init(NULL), CONFIG_ERR_PARAM);
    {
        config_ops_t bad = s_ops;

        bad.get = NULL;
        TF_CHECK_INT(config_init(&bad), CONFIG_ERR_PARAM);
    }
    TF_CHECK_INT(cfg_init(), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_NONE);
    TF_CHECK_INT(config_check(T_KEY), CONFIG_NONE);
    tf_end();

    tf_begin("config/保存与读取");
    store_reset();
    TF_CHECK_INT(cfg_init(), CONFIG_OK);
    TF_CHECK_INT(save_value(11U), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_OK);
    TF_CHECK_INT(value, 11U);
    TF_CHECK_INT(save_value(22U), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_OK);
    TF_CHECK_INT(value, 22U);
    TF_CHECK_INT(config_check(T_KEY), CONFIG_OK);

    /* 超长写入 */
    {
        uint8_t big[T_MAX_VALUE + 4U];

        memset(big, 0, sizeof(big));
        TF_CHECK_INT(config_save(T_KEY, big, sizeof(big)), CONFIG_ERR_SIZE);
    }

    /* 再读一次：值与保存时一致 */
    {
        sample_t *raw = (sample_t *)config_load(T_KEY);

        TF_CHECK(raw != NULL);
        if (raw != NULL) {
            TF_CHECK_INT(raw->value, 22U);
            ros_mem_free(raw);
        }
    }
    tf_end();

    tf_begin("config/重新初始化");
    store_reset();
    TF_CHECK_INT(cfg_init(), CONFIG_OK);
    TF_CHECK_INT(save_value(33U), CONFIG_OK);

    /* 模拟复位：数据保留，重新注入后端 */
    TF_CHECK_INT(cfg_init(), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_OK);
    TF_CHECK_INT(value, 33U);
    tf_end();

    tf_begin("config/删除与再写");
    store_reset();
    TF_CHECK_INT(cfg_init(), CONFIG_OK);
    TF_CHECK_INT(save_value(66U), CONFIG_OK);
    TF_CHECK_INT(config_delete(T_KEY), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_NONE);
    TF_CHECK_INT(config_check(T_KEY), CONFIG_NONE);
    TF_CHECK_INT(save_value(77U), CONFIG_OK);
    TF_CHECK_INT(load_value(&value), CONFIG_OK);
    TF_CHECK_INT(value, 77U);
    tf_end();
}
