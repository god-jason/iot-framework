/*
 * thing.c - 物模型定义解析（STRUCT_FROM_JSON）
 */

#include "thing.h"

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

#if THING_ENABLE_META || THING_ENABLE_EVENT || THING_ENABLE_SERVICE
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

#if THING_ENABLE_META
static const st_enum_item_t s_mode_items[] = {
    { "r", THING_MODE_R },
    { "w", THING_MODE_W },
    { "rw", THING_MODE_RW },
    { "wr", THING_MODE_RW },
};
const st_enum_t thing_mode_enum = {
    s_mode_items, (uint16_t)(sizeof(s_mode_items) / sizeof(s_mode_items[0]))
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
