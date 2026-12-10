/*
 * thing.c - 物模型定义解析（STRUCT_FROM_JSON）
 */

#include "thing.h"
#include "common.h"

#include "map.h"
#include "ros.h"
#include "libc/libc.h"
#include "struct_flatten.h"
#ifdef FS_ENABLE
#include "file_stream.h"
#endif

#include <string.h>

/* ============================== 枚举名字表 ============================== */

/* register_type 的名字表：允许带/不带 _register 后缀的别名，
 * 解析时大小写敏感，未识别名字按类型错误处理。 */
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

/* format 名字表：float/double 分别是 float32/float64 的别名 */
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
/* 事件/服务参数的数据类型名字表（仅在启用事件或服务时编译） */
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
/* 事件类型名字表：info / alert / fault（与 MQTT.md 的语义对齐） */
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

/*
 * 从 JSON 文本解析模型定义（表驱动 STRUCT_FROM_JSON）。
 *
 * 流程：释放 model 原有内容并清零 -> 解析 -> 用参数 id 覆盖 JSON 中的 id。
 * 解析失败会回滚为空模型，保证不残留半成品；因此 model 可重复加载。
 * 返回 0 成功；-1 参数非法或 JSON/类型不匹配。
 * 内存所有权：解析出的 vec/字符串由 model 持有，需用 STRUCT_FREE 释放。
 */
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
    libc_copy(model->id, sizeof(model->id), id);
    return 0;
}

/*
 * 从文件流解析模型（不把整个文件读入内存）。
 * FS_ENABLE 未启用时直接返回 -1，保持 API 可用以便上层统一调用。
 * 文件打开失败时不改动 model；解析失败与文本版一致地回滚并清零。
 */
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
    libc_copy(model->id, sizeof(model->id), id);
    return 0;
#else
    (void)model;
    (void)id;
    (void)path;
    return -1;
#endif
}

/*
 * 从 struct_flatten 生成的扁平字节还原模型。
 * 要求 struct_unflatten 恰好消费 len 字节（rc == len），否则视为数据损坏
 * 并回滚，避免只覆盖部分字段后留下不一致的模型。
 * 返回 0 成功；-1 参数非法或数据长度不匹配。
 */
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
    libc_copy(model->id, sizeof(model->id), id);
    return 0;
}

/* ============================== 模型注册表 ============================== */

/*
 * 注册表：id -> thing_model_t*。
 * 只保存调用方给的指针，不复制模型内容，因此模型的生命周期由调用方保证。
 */
static map_t s_models;
static bool  s_models_ready;

/*
 * 懒初始化注册表：map_init 失败也置 ready，避免每次调用重复尝试；
 * 失败后注册表为空，后续注册自然失败（不返回悬空状态）。
 */
static void models_ensure(void)
{
    if (!s_models_ready) {
        (void)map_init(&s_models);
        s_models_ready = true;
    }
}

/*
 * 按 id 注册模型指针（只存指针，不复制内容）。
 * 同一 id 重复注册会覆盖旧指针；模型生命周期由调用方保证。
 * 返回 0 成功；-1 参数非法（模型为空 / id 为空）或内存不足。
 */
int thing_model_register(thing_model_t *model)
{
    if (model == NULL || model->id[0] == '\0') {
        return -1;
    }
    models_ensure();

    /* 直接存指针：同 id 时 map_put 只更新值 */
    return map_put(&s_models, model->id, model) ? 0 : -1;
}

/* 按 id 反注册：只从表中移除条目，不释放模型。返回 0 成功，-1 未找到 */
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

/* 按 id 查找模型；未注册、参数为空或注册表未初始化时返回 NULL */
thing_model_t *thing_model_find(const char *id)
{
    if (id == NULL || id[0] == '\0' || !s_models_ready) {
        return NULL;
    }
    return (thing_model_t *)map_get_ptr(&s_models, id);
}

/* 已注册模型数量；注册表未初始化时返回 0 */
uint32_t thing_model_count(void)
{
    return s_models_ready ? map_size(&s_models) : 0U;
}

/* 清空注册表条目，不释放模型（模型归调用方所有） */
void thing_model_reset(void)
{
    if (s_models_ready) {
        map_clear(&s_models);
    }
}

/*
 * 释放注册表中的所有模型：先 STRUCT_FREE 释放模型内部的 vec/字符串，
 * 再 ros_mem_free 释放模型本身，最后清空表。
 * 仅适用于模型由 ros_mem 分配的场景（如 gateway 的模型池）；
 * 对静态/栈上模型调用会导致非法释放。
 */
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
            free(m);
        }
    }
    map_clear(&s_models);
}
