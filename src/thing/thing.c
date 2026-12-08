/*
 * thing.c - 物模型定义解析（STRUCT_FROM_JSON）
 */

#include "thing.h"

#include "map.h"
#include "ros.h"
#include "strings.h"
#include "struct_flatten.h"
#ifdef FS_ENABLE
#include "file_stream.h"
#endif

#include <string.h>

/* ============================== 枚举名字表 ============================== */

static const st_enum_item_t s_reg_items[] = {
    { "coil", THING_REG_COIL },
    { "discrete_input", THING_REG_DISCRETE },
    { "discrete", THING_REG_DISCRETE },
    { "holding_register", THING_REG_HOLDING },
    { "holding", THING_REG_HOLDING },
    { "input_register", THING_REG_INPUT },
    { "input", THING_REG_INPUT },
};
const st_enum_t thing_reg_enum = {
    s_reg_items, (uint16_t)(sizeof(s_reg_items) / sizeof(s_reg_items[0]))
};

static const st_enum_item_t s_fmt_items[] = {
    { "uint16", THING_FMT_U16 },
    { "int16", THING_FMT_I16 },
    { "uint32", THING_FMT_U32 },
    { "int32", THING_FMT_I32 },
    { "float32", THING_FMT_F32 },
    { "float", THING_FMT_F32 },
    { "float64", THING_FMT_F64 },
    { "double", THING_FMT_F64 },
    { "uint8", THING_FMT_U8 },
    { "int8", THING_FMT_I8 },
    { "bcd", THING_FMT_BCD },
};
const st_enum_t thing_fmt_enum = {
    s_fmt_items, (uint16_t)(sizeof(s_fmt_items) / sizeof(s_fmt_items[0]))
};

#if THING_ENABLE_EVENT || THING_ENABLE_SERVICE
static const st_enum_item_t s_dtype_items[] = {
    { "bool", THING_DT_BOOL },
    { "boolean", THING_DT_BOOL },
    { "int", THING_DT_INT },
    { "integer", THING_DT_INT },
    { "float", THING_DT_FLOAT },
    { "double", THING_DT_FLOAT },
    { "string", THING_DT_STRING },
    { "enum", THING_DT_ENUM },
};
const st_enum_t thing_dtype_enum = {
    s_dtype_items, (uint16_t)(sizeof(s_dtype_items) / sizeof(s_dtype_items[0]))
};
#endif

#if THING_ENABLE_EVENT
static const st_enum_item_t s_event_items[] = {
    { "info", THING_EVENT_INFO },
    { "alert", THING_EVENT_ALERT },
    { "fault", THING_EVENT_FAULT },
};
const st_enum_t thing_event_enum = {
    s_event_items, (uint16_t)(sizeof(s_event_items) / sizeof(s_event_items[0]))
};
#endif

/* ============================== 模型解析 ============================== */

int thing_model_from_json_text(thing_model_t *model, const char *id,
                               const char *text)
{
    if (model == NULL || id == NULL || id[0] == '\0' || text == NULL) {
        return -1;
    }
    STRUCT_FREE(thing_model_t, model);
    memset(model, 0, sizeof(*model));

    if (!STRUCT_FROM_JSON(thing_model_t, model, text, NULL, 0U)) {
        STRUCT_FREE(thing_model_t, model);
        memset(model, 0, sizeof(*model));
        return -1;
    }
    str_copy(model->id, sizeof(model->id), id);
    return 0;
}

int thing_model_from_json_file(thing_model_t *model, const char *id,
                               const char *path)
{
#ifdef FS_ENABLE
    file_stream_t fs;
    bool ok;

    if (model == NULL || id == NULL || id[0] == '\0' || path == NULL) {
        return -1;
    }
    if (file_stream_open_read(&fs, path) != 0) {
        return -1;
    }
    STRUCT_FREE(thing_model_t, model);
    memset(model, 0, sizeof(*model));

    ok = STRUCT_FROM_JSON_STREAM(thing_model_t, model, &fs.base);
    file_stream_close(&fs);
    if (!ok) {
        STRUCT_FREE(thing_model_t, model);
        memset(model, 0, sizeof(*model));
        return -1;
    }
    str_copy(model->id, sizeof(model->id), id);
    return 0;
#else
    (void)model;
    (void)id;
    (void)path;
    return -1;
#endif
}

int thing_model_from_bytes(thing_model_t *model, const char *id,
                           const void *buf, uint32_t len)
{
    int rc;

    if (model == NULL || id == NULL || id[0] == '\0' ||
        buf == NULL || len == 0U) {
        return -1;
    }
    STRUCT_FREE(thing_model_t, model);
    memset(model, 0, sizeof(*model));

    rc = struct_unflatten(thing_model_t_desc(), model, buf, len);
    if (rc != (int)len) {
        STRUCT_FREE(thing_model_t, model);
        memset(model, 0, sizeof(*model));
        return -1;
    }
    str_copy(model->id, sizeof(model->id), id);
    return 0;
}

/* ============================== 模型注册表 ============================== */

/*
 * 注册表：id -> thing_model_t*。
 * 只保存调用方给的指针，不复制模型内容，因此模型的生命周期由调用方保证。
 */
static map_t s_models;
static bool  s_models_ready;

static void models_ensure(void)
{
    if (!s_models_ready) {
        (void)map_init(&s_models);
        s_models_ready = true;
    }
}

int thing_model_register(thing_model_t *model)
{
    if (model == NULL || model->id[0] == '\0') {
        return -1;
    }
    models_ensure();

    /* 直接存指针：同 id 时 map_put 只更新值 */
    return map_put(&s_models, model->id, model) ? 0 : -1;
}

int thing_model_unregister(const char *id)
{
    if (id == NULL || id[0] == '\0' || !s_models_ready) {
        return -1;
    }
    if (!map_contains(&s_models, id)) {
        return -1;
    }
    (void)map_remove(&s_models, id);
    return 0;
}

thing_model_t *thing_model_find(const char *id)
{
    if (id == NULL || id[0] == '\0' || !s_models_ready) {
        return NULL;
    }
    return (thing_model_t *)map_get_ptr(&s_models, id);
}

uint32_t thing_model_count(void)
{
    return s_models_ready ? map_size(&s_models) : 0U;
}

void thing_model_reset(void)
{
    if (s_models_ready) {
        map_clear(&s_models);
    }
}

void thing_model_free_all(void)
{
    map_iter_t it;
    map_item_t item;

    if (!s_models_ready) {
        return;
    }
    map_iter_begin(&s_models, &it);
    while (map_iter_next(&it, &item)) {
        thing_model_t *m = (thing_model_t *)item.value;

        if (m != NULL) {
            STRUCT_FREE(thing_model_t, m);
            ros_mem_free(m);
        }
    }
    map_clear(&s_models);
}
