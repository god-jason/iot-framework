/*
 * struct.h - 结构体 <-> JSON 直接互转
 *
 * 提供两种使用方式：
 *
 * 一、描述表（适合任意结构体、嵌套/数组）
 * ------------------------------------------------------------
 *   typedef struct { int32_t x, y; } point_t;
 *
 *   static const st_field_t point_fields[] = {
 *       STF_I32(point_t, x),
 *       STF_I32(point_t, y),
 *   };
 *   static const st_desc_t point_desc = ST_DESC(point_t, point_fields);
 *
 *   typedef struct {
 *       bool      ok;
 *       char      name[16];
 *       point_t   pos;
 *       uint16_t  freqs[4];
 *       point_t   pts[2];
 *   } cfg_t;
 *
 *   static const st_field_t cfg_fields[] = {
 *       STF_BOOL(cfg_t, ok),
 *       STF_STR(cfg_t, name),
 *       STF_OBJ(cfg_t, pos, &point_desc),
 *       STF_ARR(cfg_t, freqs, VAR_UINT16),
 *       STF_ARR_OBJ(cfg_t, pts, &point_desc),
 *   };
 *   static const st_desc_t cfg_desc = ST_DESC(cfg_t, cfg_fields);
 *
 *   cfg_t c;
 *   memset(&c, 0, sizeof(c));
 *   struct_json_from_text(&cfg_desc, &c, json, 0U);
 *
 *   char out[256];
 *   struct_json_to_buf(&cfg_desc, &c, out, sizeof(out));
 *
 * 二、STRUCT_DEFINE X 宏（适合配置结构体，字段与默认值同一张表）
 * ------------------------------------------------------------
 *   #define CFG_FIELDS(X) \
 *       X(int32,  id, 0) \
 *       X(bool,   enabled, true) \
 *       X(string, name, "device", 32)
 *
 *   STRUCT_DEFINE(cfg_t, CFG_FIELDS)
 *
 *   cfg_t c;
 *   STRUCT_DEFAULTS(cfg_t, &c);
 *
 *   char *json = STRUCT_TO_JSON(cfg_t, &c);       // ros_mem 分配
 *   STRUCT_FROM_JSON(cfg_t, &c, json, NULL, 0U);  // buf/cap 已不使用
 *   var_free_json(json);
 *
 * 直连转换特点：
 *   - 单遍解析、不构造中间树、解析过程不分配堆；
 *   - 支持标量、定长字符串、嵌套结构体、标量数组、字符串数组、结构体数组；
 *   - 未知 JSON 字段递归跳过；缺失字段保留调用方原值 / 默认值；
 *   - null 表示不修改字段；
 *   - 字符串超长默认报错；STRUCT_DEFINE 生成的 from_json 按容量截断。
 */

#ifndef ST_H
#define ST_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "stream.h"
#include "var.h"
#include "var_json.h"
#include "strings.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 返回码 ============================== */

enum {
    ST_OK          = 0,
    ST_ERR_PARAM   = -1,
    ST_ERR_PARSE   = -2,
    ST_ERR_TYPE    = -3,
    ST_ERR_RANGE   = -4,
    ST_ERR_DEPTH   = -5,
    ST_ERR_IO      = -6
};

/* ============================== 描述表 ============================== */

/*
 * 字段类型直接复用 var_e：
 *   VAR_BOOL / VAR_INT8..VAR_UINT64 / VAR_FLOAT32..VAR_FLOAT64 /
 *   VAR_STRING / VAR_ARRAY / VAR_OBJECT
 */
struct st_desc;

typedef struct st_field {
    const char          *name;      /* JSON key */
    var_e                type;      /* 字段类型 */
    var_e                elem_type; /* VAR_ARRAY 元素类型；其它为 VAR_NONE */
    uint16_t             offset;    /* offsetof(parent, member) */
    uint16_t             count;     /* VAR_ARRAY 元素个数 */
    uint16_t             elem_size; /* VAR_STRING 容量 / 数组元素步长 */
    const struct st_desc *child;    /* VAR_OBJECT / 结构体数组 */
} st_field_t;

typedef struct st_desc {
    const st_field_t *fields;
    uint16_t          count;
    uint16_t          size;         /* sizeof(struct) */
} st_desc_t;

/* ============================== 直连 API ============================== */

/*
 * JSON -> 结构体（顶层必须是 object）。
 * len 为 0 时按 strlen 处理。
 * 返回 ST_OK 或负错误码；出错时结构体可能已被部分写入。
 */
int struct_json_from_text(const st_desc_t *desc, void *obj,
                          const char *text, uint32_t len);

/* 解析选项 */
#define ST_F_TRUNCATE_STR   0x0001U   /* 字符串超长时截断（默认返回 RANGE） */

/* 带选项的解析入口 */
int struct_json_from_text_ex(const st_desc_t *desc, void *obj,
                             const char *text, uint32_t len, uint32_t flags);

/*
 * 结构体 -> JSON（紧凑文本）。
 * cap 含结尾 '\0'。返回写入的字节数（不含 '\0'）或负错误码。
 */
int struct_json_to_buf(const st_desc_t *desc, const void *obj,
                       char *buf, uint32_t cap);

/* 结构体 -> JSON（ros_mem 分配的 '\0' 结尾字符串；失败返回 NULL） */
char *struct_json_to_text(const st_desc_t *desc, const void *obj);

/* 结构体 -> JSON（直接写 stream）。返回 ST_OK 或 ST_ERR_IO。 */
int struct_json_to_stream(const st_desc_t *desc, const void *obj, stream_t *out);

/* ============================== 描述表字段宏 ============================== */

#define STF_FIELD(key, ty, ety, T, m, cnt, esz, ch) \
    { (key), (var_e)(ty), (var_e)(ety), (uint16_t)offsetof(T, m), \
      (uint16_t)(cnt), (uint16_t)(esz), (ch) }

#define STF_BOOL(T, m)  STF_FIELD(#m, VAR_BOOL, VAR_NONE, T, m, 0, 0, NULL)
#define STF_I8(T, m)    STF_FIELD(#m, VAR_INT8, VAR_NONE, T, m, 0, 0, NULL)
#define STF_U8(T, m)    STF_FIELD(#m, VAR_UINT8, VAR_NONE, T, m, 0, 0, NULL)
#define STF_I16(T, m)   STF_FIELD(#m, VAR_INT16, VAR_NONE, T, m, 0, 0, NULL)
#define STF_U16(T, m)   STF_FIELD(#m, VAR_UINT16, VAR_NONE, T, m, 0, 0, NULL)
#define STF_I32(T, m)   STF_FIELD(#m, VAR_INT32, VAR_NONE, T, m, 0, 0, NULL)
#define STF_U32(T, m)   STF_FIELD(#m, VAR_UINT32, VAR_NONE, T, m, 0, 0, NULL)
#define STF_I64(T, m)   STF_FIELD(#m, VAR_INT64, VAR_NONE, T, m, 0, 0, NULL)
#define STF_U64(T, m)   STF_FIELD(#m, VAR_UINT64, VAR_NONE, T, m, 0, 0, NULL)
#define STF_F32(T, m)   STF_FIELD(#m, VAR_FLOAT32, VAR_NONE, T, m, 0, 0, NULL)
#define STF_F64(T, m)   STF_FIELD(#m, VAR_FLOAT64, VAR_NONE, T, m, 0, 0, NULL)

#define STF_STR(T, m) \
    STF_FIELD(#m, VAR_STRING, VAR_NONE, T, m, 0, sizeof(((T *)0)->m), NULL)

#define STF_OBJ(T, m, d) \
    STF_FIELD(#m, VAR_OBJECT, VAR_NONE, T, m, 0, 0, (d))

/* 标量 / 字符串数组；字符串数组的元素容量取 m[0] 的 sizeof */
#define STF_ARR(T, m, et) \
    STF_FIELD(#m, VAR_ARRAY, (et), T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), \
              (((et) == VAR_STRING) ? sizeof(((T *)0)->m[0]) : 0), NULL)

/* 结构体数组 */
#define STF_ARR_OBJ(T, m, d) \
    STF_FIELD(#m, VAR_ARRAY, VAR_OBJECT, T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), 0, (d))

#define ST_DESC(T, f) \
    { (f), (uint16_t)(sizeof(f) / sizeof((f)[0])), (uint16_t)sizeof(T) }

/* ============================== STRUCT_DEFINE X 宏 ============================== */

/* ---------------- 字段声明 ---------------- */

#define ST_FIELD_DECL(type, member, ...) ST_DECL_##type(member, __VA_ARGS__)

#define ST_DECL_bool(m, d)      bool m;
#define ST_DECL_int8(m, d)      int8_t m;
#define ST_DECL_uint8(m, d)     uint8_t m;
#define ST_DECL_int16(m, d)     int16_t m;
#define ST_DECL_uint16(m, d)    uint16_t m;
#define ST_DECL_int32(m, d)     int32_t m;
#define ST_DECL_uint32(m, d)    uint32_t m;
#define ST_DECL_int64(m, d)     int64_t m;
#define ST_DECL_uint64(m, d)    uint64_t m;
#define ST_DECL_float32(m, d)   float m;
#define ST_DECL_float64(m, d)   double m;
#define ST_DECL_string(m, ...)  char m[ST_STR_CAP(__VA_ARGS__)];

/* string 数组大小：给了容量用容量，否则用默认字面量的 sizeof */
#define ST_STR_CAP(...) \
    ST_STR_CAP_PICK(__VA_ARGS__, ST_STR_CAP_2, ST_STR_CAP_1)(__VA_ARGS__)
#define ST_STR_CAP_PICK(_1, _2, NAME, ...) NAME
#define ST_STR_CAP_1(d)      sizeof(d)
#define ST_STR_CAP_2(d, cap) (cap)

/* ---------------- struct -> var ---------------- */

#define ST_FIELD_SET(type, member, ...) ST_SET_##type(v, s, member);

#define ST_SET_bool(v, s, m) \
    (void)var_object_put_bool((v), #m, (s)->m)
#define ST_SET_int8(v, s, m) \
    (void)var_object_put_int8((v), #m, (s)->m)
#define ST_SET_uint8(v, s, m) \
    (void)var_object_put_uint8((v), #m, (s)->m)
#define ST_SET_int16(v, s, m) \
    (void)var_object_put_int16((v), #m, (s)->m)
#define ST_SET_uint16(v, s, m) \
    (void)var_object_put_uint16((v), #m, (s)->m)
#define ST_SET_int32(v, s, m) \
    (void)var_object_put_int32((v), #m, (s)->m)
#define ST_SET_uint32(v, s, m) \
    (void)var_object_put_uint32((v), #m, (s)->m)
#define ST_SET_int64(v, s, m) \
    (void)var_object_put_int64((v), #m, (s)->m)
#define ST_SET_uint64(v, s, m) \
    (void)var_object_put_uint64((v), #m, (s)->m)
#define ST_SET_float32(v, s, m) \
    (void)var_object_put_float32((v), #m, (s)->m)
#define ST_SET_float64(v, s, m) \
    (void)var_object_put_float64((v), #m, (s)->m)
#define ST_SET_string(v, s, m) \
    (void)var_object_put_str((v), #m, (s)->m)

/* ---------------- var -> struct（带默认值） ---------------- */

#define ST_FIELD_GET(type, member, ...) ST_GET_##type(v, s, member, __VA_ARGS__);

#define ST_GET_bool(v, s, m, d) do { \
    if (!var_to_bool(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_int8(v, s, m, d) do { \
    if (!var_to_int8(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_uint8(v, s, m, d) do { \
    if (!var_to_uint8(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_int16(v, s, m, d) do { \
    if (!var_to_int16(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_uint16(v, s, m, d) do { \
    if (!var_to_uint16(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_int32(v, s, m, d) do { \
    if (!var_to_int32(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_uint32(v, s, m, d) do { \
    if (!var_to_uint32(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_int64(v, s, m, d) do { \
    if (!var_to_int64(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_uint64(v, s, m, d) do { \
    if (!var_to_uint64(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_float32(v, s, m, d) do { \
    if (!var_to_float32(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_float64(v, s, m, d) do { \
    if (!var_to_float64(var_object_get((v), #m), &(s)->m)) { \
        (s)->m = (d); \
    } \
} while (0)

#define ST_GET_string(v, s, m, d, ...) do { \
    const char *_st_s = var_get_string(var_object_get((v), #m)); \
    (void)str_copy((s)->m, (uint32_t)sizeof((s)->m), \
                   (_st_s != NULL) ? _st_s : (d)); \
} while (0)

/* ---------------- 默认值（不经过 var） ---------------- */

#define ST_FIELD_DEFAULT(type, member, ...) ST_DEFAULT_##type(s, member, __VA_ARGS__)

#define ST_DEFAULT_bool(s, m, d)   (s)->m = (d);
#define ST_DEFAULT_int8(s, m, d)   (s)->m = (d);
#define ST_DEFAULT_uint8(s, m, d)  (s)->m = (d);
#define ST_DEFAULT_int16(s, m, d)  (s)->m = (d);
#define ST_DEFAULT_uint16(s, m, d) (s)->m = (d);
#define ST_DEFAULT_int32(s, m, d)  (s)->m = (d);
#define ST_DEFAULT_uint32(s, m, d) (s)->m = (d);
#define ST_DEFAULT_int64(s, m, d)  (s)->m = (d);
#define ST_DEFAULT_uint64(s, m, d) (s)->m = (d);
#define ST_DEFAULT_float32(s, m, d) (s)->m = (d);
#define ST_DEFAULT_float64(s, m, d) (s)->m = (d);
#define ST_DEFAULT_string(s, m, d, ...) \
    (void)str_copy((s)->m, (uint32_t)sizeof((s)->m), (d));

/* ---------------- X 字段表 -> 直连描述表 ----------------
 *
 * 描述表在函数作用域内生成：先 typedef name st_self_t，再用
 * offsetof(st_self_t, member) 生成字段项，因此无需修改现有
 * X(type, member, default) 宏契约。
 */

#define ST_FIELD_DESC(type, member, ...) ST_DESC_##type(member, __VA_ARGS__),

#define ST_DESC_bool(m, d)   STF_BOOL(st_self_t, m)
#define ST_DESC_int8(m, d)   STF_I8(st_self_t, m)
#define ST_DESC_uint8(m, d)  STF_U8(st_self_t, m)
#define ST_DESC_int16(m, d)  STF_I16(st_self_t, m)
#define ST_DESC_uint16(m, d) STF_U16(st_self_t, m)
#define ST_DESC_int32(m, d)  STF_I32(st_self_t, m)
#define ST_DESC_uint32(m, d) STF_U32(st_self_t, m)
#define ST_DESC_int64(m, d)  STF_I64(st_self_t, m)
#define ST_DESC_uint64(m, d) STF_U64(st_self_t, m)
#define ST_DESC_float32(m, d) STF_F32(st_self_t, m)
#define ST_DESC_float64(m, d) STF_F64(st_self_t, m)
#define ST_DESC_string(m, d, ...) STF_STR(st_self_t, m)

/* ---------------- 生成结构体与转换函数 ---------------- */

#define STRUCT_DEFINE(name, LIST) \
    typedef struct name { \
        LIST(ST_FIELD_DECL) \
    } name; \
    \
    static inline void name##_to_var(const name *s, var_t *v) { \
        if (var_object_new(v) == NULL) { \
            return; \
        } \
        LIST(ST_FIELD_SET) \
    } \
    \
    static inline void name##_from_var(const var_t *v, name *s) { \
        LIST(ST_FIELD_GET) \
    } \
    \
    static inline void name##_defaults(name *s) { \
        LIST(ST_FIELD_DEFAULT) \
    } \
    \
    static inline const st_desc_t *name##_desc(void) { \
        typedef name st_self_t; \
        static const st_field_t name##_fields[] = { LIST(ST_FIELD_DESC) }; \
        static const st_desc_t name##_d = { \
            name##_fields, \
            (uint16_t)(sizeof(name##_fields) / sizeof((name##_fields)[0])), \
            (uint16_t)sizeof(name) \
        }; \
        return &name##_d; \
    } \
    \
    static inline char *name##_to_json(const void *p) { \
        return struct_json_to_text(name##_desc(), p); \
    } \
    \
    static inline bool name##_from_json(void *p, const char *text, \
                                        char *buf, uint32_t cap) { \
        name *s = (name *)p; \
        (void)buf; \
        (void)cap; \
        name##_defaults(s); \
        return struct_json_from_text_ex(name##_desc(), s, text, 0U, \
                                        ST_F_TRUNCATE_STR) == ST_OK; \
    }

/* ============================== 调用入口 ============================== */

#define STRUCT_DEFAULTS(name, s) \
    name##_defaults((s))

#define STRUCT_TO_VAR(name, s, v) \
    name##_to_var((s), (v))

#define STRUCT_FROM_VAR(name, s, v) \
    name##_from_var((v), (s))

#define STRUCT_TO_JSON(name, s) \
    name##_to_json((s))

/* buf/cap 仅为兼容旧调用保留，直连解析不再使用 */
#define STRUCT_FROM_JSON(name, s, text, buf, cap) \
    name##_from_json((s), (text), (buf), (cap))

#ifdef __cplusplus
}
#endif

#endif /* ST_H */
