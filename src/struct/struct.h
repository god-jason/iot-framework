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
 * 复杂字段（嵌套结构体 / 数组）。子类型需先用 STRUCT_DEFINE 定义：
 * ------------------------------------------------------------
 *   #define GEO_FIELDS(X) \
 *       X(int32, x, 0) \
 *       X(int32, y, 0)
 *   STRUCT_DEFINE(geo_t, GEO_FIELDS)
 *
 *   #define ROBOT_CFG(X) \
 *       X(int32,   id, 0) \
 *       X(obj,     pos, geo_t) \
 *       X(arr,     freqs, uint16, 4) \
 *       X(arr_str,  tags, 2, 8) \
 *       X(arr_obj, pts, geo_t, 2)
 *   STRUCT_DEFINE(robot_cfg_t, ROBOT_CFG)
 *
 * 直连转换特点：
 *   - 单遍解析、不构造中间树、解析过程不分配堆；
 *   - 支持标量、定长字符串、嵌套结构体、标量数组、字符串数组、结构体数组；
 *   - STRUCT_DEFINE 的复杂字段默认值：数组清零 / 空串，嵌套结构体递归取子类型默认值；
 *   - 未知 JSON 字段递归跳过；缺失字段保留调用方原值 / 默认值；
 *   - null 表示不修改字段；
 *   - 字符串超长默认报错；STRUCT_DEFINE 生成的 from_json 按容量截断。
 */

#ifndef STRUCT_H
#define STRUCT_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "stream.h"
#include "string_stream.h"
#include "var.h"
#include "var_json.h"
#include "strings.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 是否编译枚举名字映射；空间紧张目标可置 0（枚举按普通整数处理） */
#ifndef ST_ENABLE_ENUM
#define ST_ENABLE_ENUM 1
#endif

/* 解析/扁平化的最大嵌套深度（防止不可信输入导致深递归） */
#ifndef ST_MAX_DEPTH
#define ST_MAX_DEPTH 16U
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

/*
 * 枚举名字表：结构体里仍按整数存储，JSON 序列化/解析时按表转换。
 * 表本身要求静态生命周期（名字为静态字符串）。
 */
typedef struct {
    const char *name;       /* JSON 中的枚举名 */
    int32_t     value;      /* 对应整数值 */
} st_enum_item_t;

typedef struct {
    const st_enum_item_t *items;
    uint16_t              count;
} st_enum_t;

/* 按值查枚举名；未命中返回 NULL（供宏生成的 to_var 使用） */
static inline const char *st_enum_name_lookup(const st_enum_t *tab,
                                              int32_t value)
{
    uint16_t i;

    if (tab == NULL) {
        return NULL;
    }
    for (i = 0U; i < tab->count; i++) {
        if (tab->items[i].value == value) {
            return tab->items[i].name;
        }
    }
    return NULL;
}

typedef struct st_field {
    const char          *name;      /* JSON key */
    var_e                type;      /* 字段类型 */
    var_e                elem_type; /* VAR_ARRAY 元素类型；其它为 VAR_NONE */
    uint32_t             offset;    /* offsetof(parent, member) */
    uint32_t             count;     /* VAR_ARRAY 元素个数（定长） */
    uint32_t             elem_size; /* VAR_STRING 容量 / 数组元素步长 */
    uint16_t             flags;     /* ST_FIELD_VEC 等字段标志 */
    const struct st_desc *child;    /* 子描述表（手工 STF_OBJ/STF_ARR_OBJ 用） */
    /* STRUCT_DEFINE 生成类型的子描述表访问函数（静态初始化不能调用函数，故存指针） */
    const struct st_desc *(*child_fn)(void);
} st_field_t;

/* 字段标志：VAR_ARRAY 存储在 vec_t 中（变长数组，解析时按需分配） */
#define ST_FIELD_VEC   0x0001U
/* 字段标志：整数标量/数组使用枚举名字表（child 指向 st_enum_t） */
#define ST_FIELD_ENUM  0x0002U

/* 解析选项：未知枚举名写该宽度最大值（默认返回 ST_ERR_RANGE） */
#define ST_F_ENUM_MAX      0x0002U
/*
 * 解析选项：先解析到临时对象，成功后再提交（失败时不修改目标）。
 * 仅对带 defaults_fn/free_fn 的生成类型生效（STRUCT_DEFINE）；
 * 手工 ST_DESC 表无清理回调，会退化为直接解析。
 */
#define ST_F_ROLLBACK      0x0004U

typedef struct st_desc {
    const st_field_t *fields;
    uint32_t          count;
    uint32_t          size;         /* sizeof(struct) */
    /* 可选：生成类型提供，供解析器初始化动态元素/回滚清理；手工表为 NULL */
    void            (*defaults_fn)(void *obj);
    void            (*free_fn)(void *obj);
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

/*
 * JSON -> 结构体（从 stream 读取；读到完整 JSON 对象即成功，忽略后续字节）。
 * flags 见 ST_F_TRUNCATE_STR；成功返回 ST_OK，失败返回负的 ST_ERR_*。
 */
int struct_json_from_stream(const st_desc_t *desc, void *obj, stream_t *in,
                            uint32_t flags);

/* ============================== 描述表字段宏 ============================== */

#define STF_FIELD(key, ty, ety, T, m, cnt, esz, fl, ch, cfn) \
    { (key), (var_e)(ty), (var_e)(ety), (uint32_t)offsetof(T, m), \
      (uint32_t)(cnt), (uint32_t)(esz), (uint16_t)(fl), (ch), (cfn) }

#define STF_BOOL(T, m)  STF_FIELD(#m, VAR_BOOL, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_I8(T, m)    STF_FIELD(#m, VAR_INT8, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_U8(T, m)    STF_FIELD(#m, VAR_UINT8, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_I16(T, m)   STF_FIELD(#m, VAR_INT16, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_U16(T, m)   STF_FIELD(#m, VAR_UINT16, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_I32(T, m)   STF_FIELD(#m, VAR_INT32, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_U32(T, m)   STF_FIELD(#m, VAR_UINT32, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_I64(T, m)   STF_FIELD(#m, VAR_INT64, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_U64(T, m)   STF_FIELD(#m, VAR_UINT64, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_F32(T, m)   STF_FIELD(#m, VAR_FLOAT32, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)
#define STF_F64(T, m)   STF_FIELD(#m, VAR_FLOAT64, VAR_NONE, T, m, 0, 0, 0, NULL, NULL)

#define STF_STR(T, m) \
    STF_FIELD(#m, VAR_STRING, VAR_NONE, T, m, 0, sizeof(((T *)0)->m), 0, NULL, NULL)

#define STF_OBJ(T, m, d) \
    STF_FIELD(#m, VAR_OBJECT, VAR_NONE, T, m, 0, 0, 0, (d), NULL)

/* 子描述表由函数惰性返回（供 STRUCT_DEFINE 生成的类型使用） */
#define STF_OBJ_FN(T, m, fn) \
    STF_FIELD(#m, VAR_OBJECT, VAR_NONE, T, m, 0, 0, 0, NULL, (fn))

/* 标量 / 字符串数组；字符串数组的元素容量取 m[0] 的 sizeof */
#define STF_ARR(T, m, et) \
    STF_FIELD(#m, VAR_ARRAY, (et), T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), \
              (((et) == VAR_STRING) ? sizeof(((T *)0)->m[0]) : 0), \
              0, NULL, NULL)

/* 结构体数组 */
#define STF_ARR_OBJ(T, m, d) \
    STF_FIELD(#m, VAR_ARRAY, VAR_OBJECT, T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), 0, 0, (d), NULL)

#define STF_ARR_OBJ_FN(T, m, fn) \
    STF_FIELD(#m, VAR_ARRAY, VAR_OBJECT, T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), 0, 0, NULL, (fn))

/* 变长数组：成员为 vec_t，元素类型为标量 */
#define STF_VEC(T, m, et) \
    STF_FIELD(#m, VAR_ARRAY, (et), T, m, 0, 0, ST_FIELD_VEC, NULL, NULL)

/* 变长结构体数组：成员为 vec_t，元素为子结构体 */
#define STF_VEC_OBJ(T, m, d) \
    STF_FIELD(#m, VAR_ARRAY, VAR_OBJECT, T, m, 0, 0, ST_FIELD_VEC, (d), NULL)

#define STF_VEC_OBJ_FN(T, m, fn) \
    STF_FIELD(#m, VAR_ARRAY, VAR_OBJECT, T, m, 0, 0, ST_FIELD_VEC, NULL, (fn))

/* 枚举标量：成员仍是整数，child 复用为 st_enum_t 表指针 */
#define STF_ENUM(T, ty, m, et) \
    STF_FIELD(#m, (ty), VAR_NONE, T, m, 0, sizeof(((T *)0)->m), \
              ST_FIELD_ENUM, (const struct st_desc *)(et), NULL)
#define STF_ENUM_I8(T, m, et)   STF_ENUM(T, VAR_INT8, m, et)
#define STF_ENUM_I16(T, m, et)  STF_ENUM(T, VAR_INT16, m, et)
#define STF_ENUM_I32(T, m, et)  STF_ENUM(T, VAR_INT32, m, et)
#define STF_ENUM_U8(T, m, et)   STF_ENUM(T, VAR_UINT8, m, et)
#define STF_ENUM_U16(T, m, et)  STF_ENUM(T, VAR_UINT16, m, et)
#define STF_ENUM_U32(T, m, et)  STF_ENUM(T, VAR_UINT32, m, et)

/* 枚举定长数组 / 变长数组（元素按 int32 存储） */
#define STF_ARR_ENUM(T, m, et) \
    STF_FIELD(#m, VAR_ARRAY, VAR_INT32, T, m, \
              (sizeof(((T *)0)->m) / sizeof(((T *)0)->m[0])), \
              sizeof(int32_t), ST_FIELD_ENUM, \
              (const struct st_desc *)(et), NULL)
#define STF_VEC_ENUM(T, m, et) \
    STF_FIELD(#m, VAR_ARRAY, VAR_INT32, T, m, 0, 0, \
              ST_FIELD_VEC | ST_FIELD_ENUM, \
              (const struct st_desc *)(et), NULL)

#define ST_DESC(T, f) \
    { (f), (uint32_t)(sizeof(f) / sizeof((f)[0])), (uint32_t)sizeof(T), \
      NULL, NULL }

/* ============================== STRUCT_DEFINE X 宏 ============================== */

/*
 * X(type, member, ...) 支持的 type：
 *   bool / int8 / uint8 / int16 / uint16 / int32 / uint32 / int64 / uint64 /
 *   float32 / float64                     标量
 *   string(member, "默认值"[, 容量])       定长字符串
 *   obj(member, 子类型)                    嵌套结构体（子类型须先 STRUCT_DEFINE）
 *   arr(member, 元素类型, 个数)            定长标量数组
 *   arr_str(member, 个数, 每项容量)         定长字符串数组
 *   arr_obj(member, 子类型, 个数)          定长结构体数组
 *   vec(member, 元素类型)                  变长标量数组（vec_t，解析时分配）
 *   vec_obj(member, 子类型)                变长结构体数组（vec_t，解析时分配）
 *
 * 复杂字段默认值：arr 清零；arr_str 置空串；vec / vec_obj 为空；
 * obj / arr_obj 递归取子类型默认值。
 * 含 vec / vec_obj 字段的结构体用完后调用 STRUCT_FREE 释放（递归释放嵌套/数组中的动态字段）。
 */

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

/* 枚举字段：默认 int32；enum8/16 可指定窄存储；enum_e 保留真实 C 枚举类型 */
#define ST_DECL_enum(m, et)       int32_t m;
#define ST_DECL_enum8(m, et)      int8_t m;
#define ST_DECL_enum16(m, et)     int16_t m;
#define ST_DECL_enum_u8(m, et)    uint8_t m;
#define ST_DECL_enum_u16(m, et)   uint16_t m;
#define ST_DECL_enum_u32(m, et)   uint32_t m;
/*
 * enum_e 统一按 int32 存储，避免 C 枚举宽度（-fshort-enums）与描述表
 * 的 int32 读写不一致导致的越界。T 仅用于默认值/读取时的类型转换。
 */
#define ST_DECL_enum_e(m, T, et)  int32_t m;
#define ST_DECL_arr_enum(m, n, et) int32_t m[n];
#define ST_DECL_vec_enum(m, et)   vec_t m;

/* 复杂字段声明 */
#define ST_DECL_obj(m, T)          T m;
#define ST_DECL_arr(m, T, n)       ST_CTYPE_##T m[n];
#define ST_DECL_arr_str(m, n, cap)  char m[n][cap];
#define ST_DECL_arr_obj(m, T, n)   T m[n];
#define ST_DECL_vec(m, T)          vec_t m;
#define ST_DECL_vec_obj(m, T)      vec_t m;

/* string 数组大小：给了容量用容量，否则用默认字面量的 sizeof */
#define ST_STR_CAP(...) \
    ST_STR_CAP_PICK(__VA_ARGS__, ST_STR_CAP_2, ST_STR_CAP_1)(__VA_ARGS__)
#define ST_STR_CAP_PICK(_1, _2, NAME, ...) NAME
#define ST_STR_CAP_1(d)      sizeof(d)
#define ST_STR_CAP_2(d, cap) (cap)

/* 数组元素类型标记 -> C 类型 / var_e */
#define ST_CTYPE_bool      bool
#define ST_CTYPE_int8      int8_t
#define ST_CTYPE_uint8     uint8_t
#define ST_CTYPE_int16     int16_t
#define ST_CTYPE_uint16    uint16_t
#define ST_CTYPE_int32     int32_t
#define ST_CTYPE_uint32    uint32_t
#define ST_CTYPE_int64     int64_t
#define ST_CTYPE_uint64    uint64_t
#define ST_CTYPE_float32   float
#define ST_CTYPE_float64   double

#define ST_VARTYPE_bool    VAR_BOOL
#define ST_VARTYPE_int8    VAR_INT8
#define ST_VARTYPE_uint8   VAR_UINT8
#define ST_VARTYPE_int16   VAR_INT16
#define ST_VARTYPE_uint16  VAR_UINT16
#define ST_VARTYPE_int32   VAR_INT32
#define ST_VARTYPE_uint32  VAR_UINT32
#define ST_VARTYPE_int64   VAR_INT64
#define ST_VARTYPE_uint64  VAR_UINT64
#define ST_VARTYPE_float32 VAR_FLOAT32
#define ST_VARTYPE_float64 VAR_FLOAT64

/* ---------------- struct -> var ---------------- */

#define ST_FIELD_SET(type, member, ...) \
    ST_SET_##type(v, s, member, __VA_ARGS__);

#define ST_SET_bool(v, s, m, ...) do { \
    if (!var_object_put_bool((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_int8(v, s, m, ...) do { \
    if (!var_object_put_int8((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_uint8(v, s, m, ...) do { \
    if (!var_object_put_uint8((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_int16(v, s, m, ...) do { \
    if (!var_object_put_int16((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_uint16(v, s, m, ...) do { \
    if (!var_object_put_uint16((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_int32(v, s, m, ...) do { \
    if (!var_object_put_int32((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_uint32(v, s, m, ...) do { \
    if (!var_object_put_uint32((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_int64(v, s, m, ...) do { \
    if (!var_object_put_int64((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_uint64(v, s, m, ...) do { \
    if (!var_object_put_uint64((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_float32(v, s, m, ...) do { \
    if (!var_object_put_float32((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_float64(v, s, m, ...) do { \
    if (!var_object_put_float64((v), #m, (s)->m)) return false; \
} while (0)
#define ST_SET_string(v, s, m, ...) do { \
    if (!var_object_put_str((v), #m, (s)->m)) return false; \
} while (0)

/* 枚举字段：有名字时输出字符串，未命中回退整数（与 JSON 直连保持一致） */
#define ST_SET_enum(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_int32((v), #m, (int32_t)(s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum8(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_int8((v), #m, (s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum16(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_int16((v), #m, (s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum_u8(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_uint8((v), #m, (s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum_u16(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_uint16((v), #m, (s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum_u32(v, s, m, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_uint32((v), #m, (s)->m)) { \
        return false; \
    } \
} while (0)
#define ST_SET_enum_e(v, s, m, T, et) do { \
    const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                          (int32_t)(s)->m); \
    if (_nm != NULL) { \
        if (!var_object_put_str((v), #m, _nm)) return false; \
    } else if (!var_object_put_int32((v), #m, (int32_t)(s)->m)) { \
        return false; \
    } \
} while (0)

/* 枚举数组/变长数组：逐元素输出名字或数字 */
#define ST_SET_arr_enum(v, s, m, n, et) do { \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        const char *_nm = st_enum_name_lookup((const st_enum_t *)(et), \
                                              (int32_t)(s)->m[_i]); \
        int _ok = (_nm != NULL) ? var_array_push_str(&_a, _nm) \
                                : var_array_push_int32(&_a, (s)->m[_i]); \
        if (!_ok) { var_free(&_a); return false; } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)
#define ST_SET_vec_enum(v, s, m, et) do { \
    const vec_t *_vec = &(s)->m; \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (_vec->elem_size != (uint32_t)sizeof(int32_t)) return false; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < vec_size(_vec); _i++) { \
        const int32_t *_e = (const int32_t *)vec_at(_vec, _i); \
        const char *_nm = (_e != NULL) \
            ? st_enum_name_lookup((const st_enum_t *)(et), *_e) : NULL; \
        int _ok = (_e == NULL) ? var_array_push_int32(&_a, 0) \
                 : ((_nm != NULL) ? var_array_push_str(&_a, _nm) \
                                  : var_array_push_int32(&_a, *_e)); \
        if (!_ok) { var_free(&_a); return false; } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

/* 复杂字段：借用子类型 _to_var 构造临时值，深拷贝进父对象后释放 */
#define ST_SET_obj(v, s, m, T) do { \
    var_t _c = { VAR_NONE }; \
    bool _ok = T##_to_var(&(s)->m, &_c); \
    if (_ok) { \
        _ok = var_object_put_var((v), #m, &_c); \
    } \
    var_free(&_c); \
    if (!_ok) return false; \
} while (0)

#define ST_SET_arr(v, s, m, T, n) do { \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        if (!var_array_push_##T(&_a, (s)->m[_i])) { \
            var_free(&_a); return false; \
        } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

#define ST_SET_arr_str(v, s, m, n, cap) do { \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        if (!var_array_push_str(&_a, (s)->m[_i])) { \
            var_free(&_a); return false; \
        } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

#define ST_SET_arr_obj(v, s, m, T, n) do { \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        var_t _c = { VAR_NONE }; \
        bool _ok = T##_to_var(&(s)->m[_i], &_c); \
        if (_ok) { \
            _ok = var_array_push_var(&_a, &_c); \
        } \
        var_free(&_c); \
        if (!_ok) { var_free(&_a); return false; } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

/* 变长数组：vec_t -> var 数组 */
#define ST_SET_vec(v, s, m, T) do { \
    const vec_t *_vec = &(s)->m; \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (_vec->elem_size != (uint32_t)sizeof(ST_CTYPE_##T)) return false; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < vec_size(_vec); _i++) { \
        const ST_CTYPE_##T *_e = (const ST_CTYPE_##T *)vec_at(_vec, _i); \
        if (_e != NULL && !var_array_push_##T(&_a, *_e)) { \
            var_free(&_a); return false; \
        } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

/* 变长结构体数组：vec_t -> var 对象数组 */
#define ST_SET_vec_obj(v, s, m, T) do { \
    const vec_t *_vec = &(s)->m; \
    var_t _a = { VAR_NONE }; \
    uint32_t _i; \
    if (_vec->elem_size != (uint32_t)sizeof(T)) return false; \
    if (var_array_new(&_a) == NULL) return false; \
    for (_i = 0U; _i < vec_size(_vec); _i++) { \
        const T *_e = (const T *)vec_at(_vec, _i); \
        if (_e != NULL) { \
            var_t _c = { VAR_NONE }; \
            bool _ok = T##_to_var(_e, &_c); \
            if (_ok) { \
                _ok = var_array_push_var(&_a, &_c); \
            } \
            var_free(&_c); \
            if (!_ok) { var_free(&_a); return false; } \
        } \
    } \
    if (!var_object_put_var((v), #m, &_a)) { var_free(&_a); return false; } \
    var_free(&_a); \
} while (0)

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
    const var_t *_c = var_object_get((v), #m); \
    const char *_st_s = (_c != NULL && _c->type == VAR_STRING) \
                        ? _c->value.s : NULL; \
    (void)str_copy((s)->m, (uint32_t)sizeof((s)->m), \
                   (_st_s != NULL) ? _st_s : (d)); \
} while (0)

/* 枚举字段从 var 读取底层整数（缺失/越界时置 0，不做静默截断） */
#define ST_GET_enum(v, s, m, et) do { \
    int32_t _t; \
    if (var_to_int32(var_object_get((v), #m), &_t)) { \
        (s)->m = _t; \
    } else { \
        (s)->m = 0; \
    } \
} while (0)
#define ST_GET_enum8(v, s, m, et) do { \
    int8_t _t; \
    (s)->m = var_to_int8(var_object_get((v), #m), &_t) ? _t : 0; \
} while (0)
#define ST_GET_enum16(v, s, m, et) do { \
    int16_t _t; \
    (s)->m = var_to_int16(var_object_get((v), #m), &_t) ? _t : 0; \
} while (0)
#define ST_GET_enum_u8(v, s, m, et) do { \
    uint8_t _t; \
    (s)->m = var_to_uint8(var_object_get((v), #m), &_t) ? _t : 0; \
} while (0)
#define ST_GET_enum_u16(v, s, m, et) do { \
    uint16_t _t; \
    (s)->m = var_to_uint16(var_object_get((v), #m), &_t) ? _t : 0; \
} while (0)
#define ST_GET_enum_u32(v, s, m, et) do { \
    uint32_t _t; \
    (s)->m = var_to_uint32(var_object_get((v), #m), &_t) ? _t : 0; \
} while (0)
#define ST_GET_enum_e(v, s, m, T, et) do { \
    int32_t _t; \
    (s)->m = var_to_int32(var_object_get((v), #m), &_t) ? (T)_t : (T)0; \
} while (0)
#define ST_GET_arr_enum(v, s, m, n, et)  ST_GET_arr(v, s, m, int32, n)
#define ST_GET_vec_enum(v, s, m, et)     ST_GET_vec(v, s, m, int32)

/* 复杂字段：缺失/类型不符时回落到默认值 */
#define ST_GET_obj(v, s, m, T) do { \
    const var_t *_c = var_object_get((v), #m); \
    if (_c != NULL && _c->type == VAR_OBJECT) { \
        T##_from_var(_c, &(s)->m); \
    } else { \
        T##_defaults(&(s)->m); \
    } \
} while (0)

#define ST_GET_arr(v, s, m, T, n) do { \
    const var_t *_a = var_object_get((v), #m); \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        ST_CTYPE_##T _x; \
        const var_t *_e = var_array_get(_a, _i); \
        if (_e != NULL && var_to_##T(_e, &_x)) { \
            (s)->m[_i] = _x; \
        } else { \
            (s)->m[_i] = (ST_CTYPE_##T)0; \
        } \
    } \
} while (0)

#define ST_GET_arr_str(v, s, m, n, cap) do { \
    const var_t *_a = var_object_get((v), #m); \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        const char *_e = var_array_get_str(_a, _i); \
        (void)str_copy((s)->m[_i], (uint32_t)sizeof((s)->m[_i]), \
                       (_e != NULL) ? _e : ""); \
    } \
} while (0)

#define ST_GET_arr_obj(v, s, m, T, n) do { \
    const var_t *_a = var_object_get((v), #m); \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        const var_t *_e = var_array_get(_a, _i); \
        if (_e != NULL && _e->type == VAR_OBJECT) { \
            T##_from_var(_e, &(s)->m[_i]); \
        } else { \
            T##_defaults(&(s)->m[_i]); \
        } \
    } \
} while (0)

/* 变长数组：var 数组 -> vec_t（先清空再按元素个数重建） */
#define ST_GET_vec(v, s, m, T) do { \
    const var_t *_a = var_object_get((v), #m); \
    vec_t *_vec = &(s)->m; \
    uint32_t _i; \
    vec_deinit(_vec); \
    (void)vec_init(_vec, (uint32_t)sizeof(ST_CTYPE_##T), 0U); \
    if (_a != NULL) { \
        for (_i = 0U; _i < var_array_size(_a); _i++) { \
            ST_CTYPE_##T _x; \
            const var_t *_e = var_array_get(_a, _i); \
            if (_e == NULL || !var_to_##T(_e, &_x)) { \
                _x = (ST_CTYPE_##T)0; \
            } \
            (void)vec_push(_vec, &_x); \
        } \
    } \
} while (0)

/* 变长结构体数组：var 对象数组 -> vec_t */
#define ST_GET_vec_obj(v, s, m, T) do { \
    const var_t *_a = var_object_get((v), #m); \
    vec_t *_vec = &(s)->m; \
    uint32_t _i; \
    vec_deinit(_vec); \
    (void)vec_init(_vec, (uint32_t)sizeof(T), 0U); \
    if (_a != NULL) { \
        for (_i = 0U; _i < var_array_size(_a); _i++) { \
            const var_t *_e = var_array_get(_a, _i); \
            if (_e != NULL && _e->type == VAR_OBJECT) { \
                uint32_t _n = vec_size(_vec); \
                if (vec_resize(_vec, _n + 1U) == 0) { \
                    T *_dst = (T *)vec_at(_vec, _n); \
                    if (_dst != NULL) { \
                        T##_from_var(_e, _dst); \
                    } \
                } \
            } \
        } \
    } \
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

/* 枚举默认值 */
#define ST_DEFAULT_enum(s, m, et)       (s)->m = 0;
#define ST_DEFAULT_enum8(s, m, et)      (s)->m = 0;
#define ST_DEFAULT_enum16(s, m, et)     (s)->m = 0;
#define ST_DEFAULT_enum_u8(s, m, et)    (s)->m = 0;
#define ST_DEFAULT_enum_u16(s, m, et)   (s)->m = 0;
#define ST_DEFAULT_enum_u32(s, m, et)   (s)->m = 0;
#define ST_DEFAULT_enum_e(s, m, T, et)  (s)->m = (T)0;
#define ST_DEFAULT_arr_enum(s, m, n, et) ST_DEFAULT_arr(s, m, int32, n)
#define ST_DEFAULT_vec_enum(s, m, et)   ST_DEFAULT_vec(s, m, int32)

/* 复杂字段默认值 */
#define ST_DEFAULT_obj(s, m, T) \
    T##_defaults(&(s)->m);

#define ST_DEFAULT_arr(s, m, T, n) do { \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        (s)->m[_i] = (ST_CTYPE_##T)0; \
    } \
} while (0);

#define ST_DEFAULT_arr_str(s, m, n, cap) do { \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        (s)->m[_i][0] = '\0'; \
    } \
} while (0);

#define ST_DEFAULT_arr_obj(s, m, T, n) do { \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        T##_defaults(&(s)->m[_i]); \
    } \
} while (0);

/* 变长数组默认值：空表（要求结构体已清零或已释放，避免覆盖旧指针） */
#define ST_DEFAULT_vec(s, m, T) do { \
    (void)vec_init(&(s)->m, (uint32_t)sizeof(ST_CTYPE_##T), 0U); \
} while (0);

#define ST_DEFAULT_vec_obj(s, m, T) do { \
    (void)vec_init(&(s)->m, (uint32_t)sizeof(T), 0U); \
} while (0);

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

/* 枚举描述：child 复用为 st_enum_t 表指针 */
#define ST_DESC_enum(m, et)       STF_ENUM_I32(st_self_t, m, et)
#define ST_DESC_enum8(m, et)      STF_ENUM_I8(st_self_t, m, et)
#define ST_DESC_enum16(m, et)     STF_ENUM_I16(st_self_t, m, et)
#define ST_DESC_enum_u8(m, et)    STF_ENUM_U8(st_self_t, m, et)
#define ST_DESC_enum_u16(m, et)   STF_ENUM_U16(st_self_t, m, et)
#define ST_DESC_enum_u32(m, et)   STF_ENUM_U32(st_self_t, m, et)
#define ST_DESC_enum_e(m, T, et)  STF_ENUM_I32(st_self_t, m, et)
#define ST_DESC_arr_enum(m, n, et) STF_ARR_ENUM(st_self_t, m, et)
#define ST_DESC_vec_enum(m, et)   STF_VEC_ENUM(st_self_t, m, et)

/* 复杂字段：子类型通过 *_desc() 函数惰性获取，可安全用于静态初始化 */
#define ST_DESC_obj(m, T)         STF_OBJ_FN(st_self_t, m, T##_desc)
#define ST_DESC_arr(m, T, n)      STF_ARR(st_self_t, m, ST_VARTYPE_##T)
#define ST_DESC_arr_str(m, n, cap) STF_ARR(st_self_t, m, VAR_STRING)
#define ST_DESC_arr_obj(m, T, n)  STF_ARR_OBJ_FN(st_self_t, m, T##_desc)
#define ST_DESC_vec(m, T)         STF_VEC(st_self_t, m, ST_VARTYPE_##T)
#define ST_DESC_vec_obj(m, T)     STF_VEC_OBJ_FN(st_self_t, m, T##_desc)

/* ---------------- 释放变长字段 ---------------- */

#define ST_FIELD_FREE(type, member, ...) ST_FREE_##type(s, member, __VA_ARGS__)

#define ST_FREE_bool(s, m, ...)    do { } while (0);
#define ST_FREE_int8(s, m, ...)    do { } while (0);
#define ST_FREE_uint8(s, m, ...)   do { } while (0);
#define ST_FREE_int16(s, m, ...)   do { } while (0);
#define ST_FREE_uint16(s, m, ...)  do { } while (0);
#define ST_FREE_int32(s, m, ...)   do { } while (0);
#define ST_FREE_uint32(s, m, ...)  do { } while (0);
#define ST_FREE_int64(s, m, ...)   do { } while (0);
#define ST_FREE_uint64(s, m, ...)  do { } while (0);
#define ST_FREE_float32(s, m, ...) do { } while (0);
#define ST_FREE_float64(s, m, ...) do { } while (0);
#define ST_FREE_string(s, m, ...)  do { } while (0);
#define ST_FREE_arr(s, m, ...)     do { } while (0);
#define ST_FREE_arr_str(s, m, ...)  do { } while (0);

/* 枚举字段无动态资源 */
#define ST_FREE_enum(s, m, ...)      do { } while (0);
#define ST_FREE_enum8(s, m, ...)     do { } while (0);
#define ST_FREE_enum16(s, m, ...)    do { } while (0);
#define ST_FREE_enum_u8(s, m, ...)   do { } while (0);
#define ST_FREE_enum_u16(s, m, ...)  do { } while (0);
#define ST_FREE_enum_u32(s, m, ...)  do { } while (0);
#define ST_FREE_enum_e(s, m, ...)    do { } while (0);
#define ST_FREE_arr_enum(s, m, ...)  do { } while (0);
#define ST_FREE_vec_enum(s, m, et)   vec_deinit(&(s)->m);

#define ST_FREE_vec(s, m, T)       vec_deinit(&(s)->m);
#define ST_FREE_obj(s, m, T)       T##_free(&(s)->m);

#define ST_FREE_vec_obj(s, m, T) do { \
    vec_t *_vec = &(s)->m; \
    uint32_t _i; \
    for (_i = 0U; _i < vec_size(_vec); _i++) { \
        T *_e = (T *)vec_at(_vec, _i); \
        if (_e != NULL) { \
            T##_free(_e); \
        } \
    } \
    vec_deinit(_vec); \
} while (0);

#define ST_FREE_arr_obj(s, m, T, n) do { \
    uint32_t _i; \
    for (_i = 0U; _i < (uint32_t)(n); _i++) { \
        T##_free(&(s)->m[_i]); \
    } \
} while (0);

/* ---------------- 生成结构体与转换函数 ---------------- */

#define STRUCT_DEFINE(name, LIST) \
    typedef struct name { \
        LIST(ST_FIELD_DECL) \
    } name; \
    \
    static inline bool name##_to_var(const name *s, var_t *v) { \
        if (var_object_new(v) == NULL) { \
            return false; \
        } \
        LIST(ST_FIELD_SET) \
        return true; \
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
    static inline void name##_free(name *s) { \
        (void)s; \
        LIST(ST_FIELD_FREE) \
    } \
    \
    static inline const st_desc_t *name##_desc(void) { \
        typedef name st_self_t; \
        static const st_field_t name##_fields[] = { LIST(ST_FIELD_DESC) }; \
        static const st_desc_t name##_d = { \
            name##_fields, \
            (uint32_t)(sizeof(name##_fields) / sizeof((name##_fields)[0])), \
            (uint32_t)sizeof(name), \
            (void (*)(void *))name##_defaults, \
            (void (*)(void *))name##_free \
        }; \
        return &name##_d; \
    } \
    \
    static inline int name##_to_json_stream(const void *p, stream_t *out) { \
        return struct_json_to_stream(name##_desc(), p, out); \
    } \
    \
    static inline bool name##_from_json_stream(void *p, stream_t *in) { \
        name *s = (name *)p; \
        name##_defaults(s); \
        return struct_json_from_stream(name##_desc(), s, in, \
                                       ST_F_TRUNCATE_STR) == ST_OK; \
    } \
    \
    static inline char *name##_to_json(const void *p) { \
        return struct_json_to_text(name##_desc(), p); \
    } \
    \
    static inline bool name##_from_json(void *p, const char *text, \
                                        char *buf, uint32_t cap) { \
        string_stream_t ss; \
        (void)buf; \
        (void)cap; \
        if (text == NULL || \
            string_stream_open_read(&ss, text, (uint32_t)strlen(text)) != 0) { \
            return false; \
        } \
        return name##_from_json_stream(p, (stream_t *)&ss); \
    } \
    \
    static inline int name##_flatten(const void *p, void *buf, uint32_t cap) { \
        return struct_flatten(name##_desc(), p, buf, cap); \
    } \
    \
    static inline int name##_unflatten(void *p, const void *buf, uint32_t len) { \
        name##_defaults((name *)p);     /* 保证 vec 等字段处于可释放状态 */ \
        return struct_unflatten(name##_desc(), p, buf, len); \
    }

/* ============================== 调用入口 ============================== */

#define STRUCT_DEFAULTS(name, s) \
    name##_defaults((s))

/* 释放 vec 等动态字段（可重复调用；不释放嵌套结构体自身的内存） */
#define STRUCT_FREE(name, s) \
    name##_free((s))

/* 释放并恢复默认值：重复解析/重新加载配置前调用，避免旧 vec 泄漏 */
#define STRUCT_RESET(name, s) \
    do { \
        STRUCT_FREE(name, (s)); \
        STRUCT_DEFAULTS(name, (s)); \
    } while (0)

#define STRUCT_TO_VAR(name, s, v) \
    name##_to_var((s), (v))

#define STRUCT_FROM_VAR(name, s, v) \
    name##_from_var((v), (s))

/* 结构体 -> JSON（写 stream_t） */
#define STRUCT_TO_JSON_STREAM(name, s, out) \
    name##_to_json_stream((s), (out))

/* JSON stream -> 结构体（先填默认值；成功返回 bool） */
#define STRUCT_FROM_JSON_STREAM(name, s, in) \
    name##_from_json_stream((s), (in))

#define STRUCT_TO_JSON(name, s) \
    name##_to_json((s))

/* buf/cap 仅为兼容旧调用保留，直连解析不再使用 */
#define STRUCT_FROM_JSON(name, s, text, buf, cap) \
    name##_from_json((s), (text), (buf), (cap))

#ifdef __cplusplus
}
#endif

/* 扁平化接口供 STRUCT_DEFINE 生成的 name##_flatten/_unflatten 使用 */
#include "struct_flatten.h"

#endif /* STRUCT_H */
