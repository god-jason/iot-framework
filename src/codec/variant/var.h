/*
 * var.h - 通用值容器（类型标记 + 联合体）
 * ============================================================================
 *
 * 用联合体承载布尔 / 8~64 位有符号与无符号整数 / 32/64 位浮点 /
 * 字符串 / 数组 / 对象。type 字段标明当前有效成员。
 *
 * 读写接口分两类：
 *   - var_set_xxx / var_get_xxx：严格匹配类型，不做转换；
 *   - var_to_xxx：带类型转换的读取，失败返回 false。
 *
 * 引用与所有权：
 *   - STRING 为借用的 NUL 结尾字符串，var 不负责释放；
 *   - ARRAY（vec_t*）与 OBJECT（map_t*）可通过 var_array_new/var_object_new
 *     或 var_from_json_ex 创建，此时容器与元素由 ros_mem 分配，归 var 所有，
 *     使用结束后调用 var_free() 释放；
 *   - 也可以 set_array/set_object 借用外部容器，此时不要对 var 调用 var_free。
 *
 * 线程安全：var_t 及其容器均不加锁，跨任务共享同一棵 var 树时必须由调用方
 * 使用互斥量保护（容器遍历/修改不能并发）。
 */

#ifndef VAR_H
#define VAR_H

#include <stdbool.h>
#include <stdint.h>

#include "vec.h"
#include "map.h"

/*
 * 释放/克隆允许的最大嵌套深度。
 * 超出后不再递归：释放会回收当前容器本身（更深节点可能残留），克隆直接失败。
 * JSON 解析另有 VAR_JSON_MAX_DEPTH（通常更小）。
 */
#ifndef VAR_MAX_DEPTH
#define VAR_MAX_DEPTH 16U
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* ============================================================================
 * 类型与基础读写
 * ==========================================================================*/

/* 当前有效成员 */
typedef enum {
    VAR_NONE = 0,   /* 空值（未设置） */
    VAR_BOOL,       /* value.b */
    VAR_INT8,       /* value.i8 */
    VAR_UINT8,      /* value.u8 */
    VAR_INT16,      /* value.i16 */
    VAR_UINT16,     /* value.u16 */
    VAR_INT32,      /* value.i32 */
    VAR_UINT32,     /* value.u32 */
    VAR_INT64,      /* value.i64 */
    VAR_UINT64,     /* value.u64 */
    VAR_FLOAT32,    /* value.f32 */
    VAR_FLOAT64,    /* value.f64 */
    VAR_STRING,     /* value.s，只读 NUL 结尾字符串 */
    VAR_ARRAY,      /* value.arr，vec_t* */
    VAR_OBJECT      /* value.obj，map_t* */
} var_e;

typedef struct {
    var_e type;
    union {
        bool      b;
        int8_t    i8;
        uint8_t   u8;
        int16_t   i16;
        uint16_t  u16;
        int32_t   i32;
        uint32_t  u32;
        int64_t   i64;
        uint64_t  u64;
        float     f32;
        double    f64;
        const char *s;
        vec_t    *arr;
        map_t    *obj;
    } value;
} var_t;

/* 置为空值（内联）：仅改类型标记，不清理 value 联合体 */
static inline void var_init(var_t *v)
{
    v->type = VAR_NONE;
}

/* 设置值（内联，不做空指针检查）：写入对应成员并更新 type */
static inline void var_set_bool(var_t *v, bool value)
{
    v->type = VAR_BOOL;
    v->value.b = value;
}
static inline void var_set_int8(var_t *v, int8_t value)
{
    v->type = VAR_INT8;
    v->value.i8 = value;
}
static inline void var_set_uint8(var_t *v, uint8_t value)
{
    v->type = VAR_UINT8;
    v->value.u8 = value;
}
static inline void var_set_int16(var_t *v, int16_t value)
{
    v->type = VAR_INT16;
    v->value.i16 = value;
}
static inline void var_set_uint16(var_t *v, uint16_t value)
{
    v->type = VAR_UINT16;
    v->value.u16 = value;
}
static inline void var_set_int32(var_t *v, int32_t value)
{
    v->type = VAR_INT32;
    v->value.i32 = value;
}
static inline void var_set_uint32(var_t *v, uint32_t value)
{
    v->type = VAR_UINT32;
    v->value.u32 = value;
}
static inline void var_set_int64(var_t *v, int64_t value)
{
    v->type = VAR_INT64;
    v->value.i64 = value;
}
static inline void var_set_uint64(var_t *v, uint64_t value)
{
    v->type = VAR_UINT64;
    v->value.u64 = value;
}
static inline void var_set_float32(var_t *v, float value)
{
    v->type = VAR_FLOAT32;
    v->value.f32 = value;
}
static inline void var_set_float64(var_t *v, double value)
{
    v->type = VAR_FLOAT64;
    v->value.f64 = value;
}
static inline void var_set_string(var_t *v, const char *value)
{
    v->type = VAR_STRING;
    v->value.s = value;
}
static inline void var_set_array(var_t *v, vec_t *value)
{
    v->type = VAR_ARRAY;
    v->value.arr = value;
}
static inline void var_set_object(var_t *v, map_t *value)
{
    v->type = VAR_OBJECT;
    v->value.obj = value;
}

/* 是否为空值；v 为 NULL 时返回 true */
bool var_is_none(const var_t *v);

/* 严格读取（内联）：不检查空指针与类型，直接返回对应成员 */
static inline bool var_get_bool(const var_t *v)
{
    return v->value.b;
}
static inline int8_t var_get_int8(const var_t *v)
{
    return v->value.i8;
}
static inline uint8_t var_get_uint8(const var_t *v)
{
    return v->value.u8;
}
static inline int16_t var_get_int16(const var_t *v)
{
    return v->value.i16;
}
static inline uint16_t var_get_uint16(const var_t *v)
{
    return v->value.u16;
}
static inline int32_t var_get_int32(const var_t *v)
{
    return v->value.i32;
}
static inline uint32_t var_get_uint32(const var_t *v)
{
    return v->value.u32;
}
static inline int64_t var_get_int64(const var_t *v)
{
    return v->value.i64;
}
static inline uint64_t var_get_uint64(const var_t *v)
{
    return v->value.u64;
}
static inline float var_get_float32(const var_t *v)
{
    return v->value.f32;
}
static inline double var_get_float64(const var_t *v)
{
    return v->value.f64;
}

/* 引用读取（内联）：不检查空指针与类型，直接返回对应成员 */
static inline const char *var_get_string(const var_t *v)
{
    return v->value.s;
}
static inline vec_t *var_get_array(const var_t *v)
{
    return v->value.arr;
}
static inline map_t *var_get_object(const var_t *v)
{
    return v->value.obj;
}

/* ============================================================================
 * 类型转换
 *
 * 支持标量之间的转换（bool / 各宽度整数 / 浮点 / 字符串）。
 * 数值转换失败（越界、NaN/Inf、字符串无法解析）返回 false 且不写 out。
 * 字符串转整数按 json_parse_int64（物模型规则）：允许首尾空白、H/I/C/D 前缀
 * 与 0x 十六进制；字符串转浮点接受十进制小数/指数。
 * var_to_bool：数值 != 0 为 true；字符串优先按布尔文本解析，否则非空为 true。
 * var_to_string：按十进制输出；缓冲区不足返回 false。
 * ==========================================================================*/

bool var_to_bool(const var_t *v, bool *out);
bool var_to_int8(const var_t *v, int8_t *out);
bool var_to_uint8(const var_t *v, uint8_t *out);
bool var_to_int16(const var_t *v, int16_t *out);
bool var_to_uint16(const var_t *v, uint16_t *out);
bool var_to_int32(const var_t *v, int32_t *out);
bool var_to_uint32(const var_t *v, uint32_t *out);
bool var_to_int64(const var_t *v, int64_t *out);
bool var_to_uint64(const var_t *v, uint64_t *out);
bool var_to_float32(const var_t *v, float *out);
bool var_to_float64(const var_t *v, double *out);
bool var_to_string(const var_t *v, char *buf, uint32_t size);

/* ============================================================================
 * 生命周期
 * ==========================================================================*/

/* 释放并置空（等价 var_free，语义更明确的别名） */
void var_reset(var_t *v);

/*
 * 递归释放复杂类型并置为空值：
 *   - ARRAY：逐元素 var_free，再 vec_deinit + 释放 vec_t 本身；
 *   - OBJECT：逐 value（var_t*）var_free 并释放，再 map_deinit + 释放 map_t；
 *   - 标量与字符串不释放（字符串是借用引用）。
 * 约定：容器与元素均由 ros_mem 分配、归该 var 所有；只是借用的容器
 * 不要调用 var_free。嵌套超过 8 层时不再深入（防止循环引用）。
 * 调用后 v 置为 VAR_NONE。v 可为 NULL。
 */
void var_free(var_t *v);

/*
 * 深拷贝：标量/字符串直接复制（字符串仍为借用引用），
 * ARRAY/OBJECT 递归分配新容器与元素，所有权归 dst，可用 var_free 释放。
 * 返回 true 成功；src/dst 为 NULL、深度超限或内存不足返回 false
 * （dst 置为 VAR_NONE，已分配的临时内存全部释放）。
 */
bool var_clone(const var_t *src, var_t *dst);

/*
 * 带字符串私有副本的深拷贝：
 *   容器同 var_clone；STRING 会复制到调用方提供的 strbuf（顺序追加），
 *   dst 中的字符串因此不依赖 src 的生命周期。
 *   used 为已用字节数（输入/输出，可为 NULL 表示从 0 开始）；
 *   空间不足返回 false 且 dst 置空、已分配资源全部释放。
 */
bool var_clone_text(const var_t *src, var_t *dst, char *strbuf,
                    uint32_t strcap, uint32_t *used);

/* ============================================================================
 * 对象（VAR_OBJECT）
 *
 * 容器与元素由 ros_mem 分配，所有权归 var，可直接 var_free 释放。
 * ==========================================================================*/

/*
 * 把 v 初始化为空对象并返回内部 map；v 原值会被直接覆盖（不释放旧值）。
 * 失败返回 NULL，此时 v 为 VAR_NONE。
 */
map_t *var_object_new(var_t *v);

/* 写入键值；键已存在时释放旧值并覆盖。失败返回 false */
bool var_object_put_bool(var_t *v, const char *key, bool value);
bool var_object_put_int8(var_t *v, const char *key, int8_t value);
bool var_object_put_uint8(var_t *v, const char *key, uint8_t value);
bool var_object_put_int16(var_t *v, const char *key, int16_t value);
bool var_object_put_uint16(var_t *v, const char *key, uint16_t value);
bool var_object_put_int32(var_t *v, const char *key, int32_t value);
bool var_object_put_uint32(var_t *v, const char *key, uint32_t value);
bool var_object_put_int64(var_t *v, const char *key, int64_t value);
bool var_object_put_uint64(var_t *v, const char *key, uint64_t value);
bool var_object_put_float32(var_t *v, const char *key, float value);
bool var_object_put_float64(var_t *v, const char *key, double value);
bool var_object_put_str(var_t *v, const char *key, const char *value);

/* 深拷贝 value 后写入（value 可为标量或容器） */
bool var_object_put_var(var_t *v, const char *key, const var_t *value);

/*
 * 转移 value 的所有权写入对象（不递归克隆，仅复制一个 var_t 节点）：
 * 成功后 value 被置为 VAR_NONE；失败时 value 仍归调用方。
 * 解析器等"已经拥有值"的场景使用，避免对整棵子树重复深拷贝。
 */
bool var_object_take(var_t *v, const char *key, var_t *value);

/*
 * 就地更新：键存在且类型一致时直接改写（不分配）；否则按 value 深拷贝写入。
 * 用于周期复用同一棵 var 树（如网关上报）。
 */
bool var_object_update(var_t *v, const char *key, const var_t *value);

/* 读取成员；v 不是对象或键不存在返回 NULL */
const var_t *var_object_get(const var_t *v, const char *key);

/* 严格读取成员（内联）：不检查 v/key，键不存在或类型不符时行为未定义 */
static inline bool var_object_get_bool(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.b;
}
static inline int8_t var_object_get_int8(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.i8;
}
static inline uint8_t var_object_get_uint8(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.u8;
}
static inline int16_t var_object_get_int16(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.i16;
}
static inline uint16_t var_object_get_uint16(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.u16;
}
static inline int32_t var_object_get_int32(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.i32;
}
static inline uint32_t var_object_get_uint32(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.u32;
}
static inline int64_t var_object_get_int64(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.i64;
}
static inline uint64_t var_object_get_uint64(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.u64;
}
static inline float var_object_get_float32(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.f32;
}
static inline double var_object_get_float64(const var_t *v, const char *key)
{
    return var_object_get(v, key)->value.f64;
}

/* 读取字符串成员；类型不符返回 NULL */
const char *var_object_get_str(const var_t *v, const char *key);

/* 安全读取：键不存在/类型不符/转换失败时返回默认值 */
static inline int32_t var_object_get_int32_or(const var_t *v, const char *key,
                                              int32_t def)
{
    const var_t *e = var_object_get(v, key);
    int32_t x;

    return (e != NULL && var_to_int32(e, &x)) ? x : def;
}
static inline uint32_t var_object_get_uint32_or(const var_t *v, const char *key,
                                                uint32_t def)
{
    const var_t *e = var_object_get(v, key);
    uint32_t x;

    return (e != NULL && var_to_uint32(e, &x)) ? x : def;
}
static inline float var_object_get_float32_or(const var_t *v, const char *key,
                                              float def)
{
    const var_t *e = var_object_get(v, key);
    float x;

    return (e != NULL && var_to_float32(e, &x)) ? x : def;
}
static inline bool var_object_get_bool_or(const var_t *v, const char *key,
                                          bool def)
{
    const var_t *e = var_object_get(v, key);
    bool x;

    return (e != NULL && var_to_bool(e, &x)) ? x : def;
}
static inline const char *var_object_get_str_or(const var_t *v, const char *key,
                                                const char *def)
{
    const char *s = var_object_get_str(v, key);

    return (s != NULL) ? s : def;
}

/* 成员个数 / 是否包含键 */
uint32_t var_object_size(const var_t *v);
bool var_object_has(const var_t *v, const char *key);

/* 删除成员（释放值）；不存在返回 false */
bool var_object_remove(var_t *v, const char *key);

/* 清空全部成员（保留对象容器本身） */
void var_object_clear(var_t *v);

/* ============================================================================
 * 数组（VAR_ARRAY）
 *
 * vec 元素固定为 var_t，容器与元素由 ros_mem 分配，所有权归 var。
 * ==========================================================================*/

/*
 * 把 v 初始化为空数组并返回内部 vec；v 原值会被直接覆盖（不释放旧值）。
 * 失败返回 NULL，此时 v 为 VAR_NONE。
 */
vec_t *var_array_new(var_t *v);

/* 追加元素；失败返回 false */
bool var_array_push_bool(var_t *v, bool value);
bool var_array_push_int8(var_t *v, int8_t value);
bool var_array_push_uint8(var_t *v, uint8_t value);
bool var_array_push_int16(var_t *v, int16_t value);
bool var_array_push_uint16(var_t *v, uint16_t value);
bool var_array_push_int32(var_t *v, int32_t value);
bool var_array_push_uint32(var_t *v, uint32_t value);
bool var_array_push_int64(var_t *v, int64_t value);
bool var_array_push_uint64(var_t *v, uint64_t value);
bool var_array_push_float32(var_t *v, float value);
bool var_array_push_float64(var_t *v, double value);
bool var_array_push_str(var_t *v, const char *value);

/* 深拷贝 value 后追加（value 可为标量或容器） */
bool var_array_push_var(var_t *v, const var_t *value);

/* 转移 value 的所有权追加（成功后 value 置空，失败归调用方） */
bool var_array_take(var_t *v, var_t *value);

/* 元素个数；v 不是数组返回 0 */
uint32_t var_array_size(const var_t *v);

/* 按下标读取；越界或 v 不是数组返回 NULL */
const var_t *var_array_get(const var_t *v, uint32_t index);

/* 严格读取元素（内联）：不检查 v/index，越界或类型不符时行为未定义 */
static inline bool var_array_get_bool(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.b;
}
static inline int8_t var_array_get_int8(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.i8;
}
static inline uint8_t var_array_get_uint8(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.u8;
}
static inline int16_t var_array_get_int16(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.i16;
}
static inline uint16_t var_array_get_uint16(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.u16;
}
static inline int32_t var_array_get_int32(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.i32;
}
static inline uint32_t var_array_get_uint32(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.u32;
}
static inline int64_t var_array_get_int64(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.i64;
}
static inline uint64_t var_array_get_uint64(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.u64;
}
static inline float var_array_get_float32(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.f32;
}
static inline double var_array_get_float64(const var_t *v, uint32_t index)
{
    return var_array_get(v, index)->value.f64;
}

/* 按下标读取字符串元素；类型不符返回 NULL */
const char *var_array_get_str(const var_t *v, uint32_t index);

/* 安全读取：越界/类型不符/转换失败时返回默认值 */
static inline int32_t var_array_get_int32_or(const var_t *v, uint32_t index,
                                             int32_t def)
{
    const var_t *e = var_array_get(v, index);
    int32_t x;

    return (e != NULL && var_to_int32(e, &x)) ? x : def;
}
static inline uint32_t var_array_get_uint32_or(const var_t *v, uint32_t index,
                                               uint32_t def)
{
    const var_t *e = var_array_get(v, index);
    uint32_t x;

    return (e != NULL && var_to_uint32(e, &x)) ? x : def;
}
static inline float var_array_get_float32_or(const var_t *v, uint32_t index,
                                             float def)
{
    const var_t *e = var_array_get(v, index);
    float x;

    return (e != NULL && var_to_float32(e, &x)) ? x : def;
}

/* 删除指定下标元素并释放；越界返回 false */
bool var_array_remove(var_t *v, uint32_t index);

/* 弹出末尾元素；out 非 NULL 时转移所有权，否则直接释放 */
bool var_array_pop(var_t *v, var_t *out);

/* 清空全部元素（保留数组容器本身） */
void var_array_clear(var_t *v);

/* ============================================================================
 * 遍历
 *
 * 回调返回 false 表示提前停止。函数返回 true 表示完整遍历（含空容器），
 * 返回 false 表示参数非法或回调中途停止。
 * ==========================================================================*/

/* 数组遍历：index 从 0 开始 */
typedef bool (*var_array_foreach_fn)(uint32_t index, const var_t *elem,
                                     void *ctx);
bool var_array_foreach(const var_t *v, var_array_foreach_fn cb, void *ctx);

/* 带 stopped 出参的版本：区分“回调提前停止”和“参数非法” */
bool var_array_foreach_ex(const var_t *v, var_array_foreach_fn cb, void *ctx,
                          bool *stopped);

/* 对象遍历：按键升序，value 可能为 NULL */
typedef bool (*var_object_foreach_fn)(const char *key, const var_t *value,
                                      void *ctx);
bool var_object_foreach(const var_t *v, var_object_foreach_fn cb, void *ctx);

/* 带 stopped 出参的版本 */
bool var_object_foreach_ex(const var_t *v, var_object_foreach_fn cb,
                           void *ctx, bool *stopped);

#ifdef __cplusplus
}
#endif

#endif /* VAR_H */
