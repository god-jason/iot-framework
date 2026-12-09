/*
 * thing.h - 物模型定义（属性 / 事件 / 服务）与模型解析
 *
 * 模型结构与 var_t / JSON 的映射由 STRUCT_DEFINE 生成，可复用
 * struct_json / struct_flatten。
 *
 * 寄存器块 / 位图的二进制编解码在 src/protocols/modbus/modbus_decode.h：
 *   - 寄存器块（uint16_t 数组）与线圈/离散输入位图（uint8_t 位图）；
 *   - 支持格式：u8/i8/u16/i16/u32/i32/f32/f64/bcd；
 *   - 支持字/字节序（little_endian）、bit 位、倍率 rate 与偏移 correct。
 *
 * 本模块不依赖 gateway，也不做 IO；常规读取块（pollers）由协议
 * normalize 后写回模型，gateway 只负责模型池、文件加载与持久化。
 */

#ifndef THING_H
#define THING_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "vec.h"
#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 容量（可编译期覆盖） ============================== */

#ifndef THING_ID_MAX
#define THING_ID_MAX   32U
#endif
#ifndef THING_KEY_MAX
#define THING_KEY_MAX  24U
#endif
#ifndef THING_NAME_MAX
#define THING_NAME_MAX 40U
#endif
#ifndef THING_UNIT_MAX
#define THING_UNIT_MAX 16U
#endif

/* 模型字段裁剪（默认关闭；需要事件/服务的构建显式置 1 开启） */
#ifndef THING_ENABLE_EVENT
#define THING_ENABLE_EVENT 0
#endif
#ifndef THING_ENABLE_SERVICE
#define THING_ENABLE_SERVICE 0
#endif

/* ============================== 枚举 ============================== */

/* 寄存器类型（JSON 键 register_type；register 是 C 关键字不能作成员名） */
typedef enum {
    THING_REG_COIL = 1,
    THING_REG_DISCRETE = 2,
    THING_REG_HOLDING = 3,
    THING_REG_INPUT = 4
} thing_reg_t;

/* 寄存器存储格式（与物模型 format 字段一致） */
typedef enum {
    THING_FMT_U16 = 0,
    THING_FMT_I16,
    THING_FMT_U32,
    THING_FMT_I32,
    THING_FMT_F32,
    THING_FMT_F64,
    THING_FMT_U8,
    THING_FMT_I8,
    THING_FMT_BCD
} thing_fmt_t;

/* 平台数据类型（事件/服务参数使用，编解码不依赖） */
typedef enum {
    THING_DT_UNKNOWN = 0,
    THING_DT_BOOL,
    THING_DT_INT,
    THING_DT_FLOAT,
    THING_DT_STRING,
    THING_DT_ENUM
} thing_dtype_t;

/* 事件类型（对齐 src/iot/master/MQTT.md：info / alert / fault） */
typedef enum {
    THING_EVENT_INFO = 0,
    THING_EVENT_ALERT,
    THING_EVENT_FAULT
} thing_event_type_t;

/* ============================== 模型定义 ============================== */

/*
 * 枚举名字表（定义在 thing.c）：
 *   模型字段按整数存储；JSON 在启用 ST_ENABLE_ENUM 时接受/输出名字，
 *   未识别的名字在解析时返回类型错误。
 */
extern const st_enum_t thing_reg_enum;
extern const st_enum_t thing_fmt_enum;
extern const st_enum_t thing_dtype_enum;
extern const st_enum_t thing_event_enum;

/*
 * 属性定义。
 *   register_type/address/format/little_endian/bit  二进制寄存器映射；
 *   rate/correct         工程值 = 原始值 * rate + correct；
 *   poller               所属读取块下标，运行期由使用方计算（0xFFFF = 未分配）。
 *
 * 字段统一用 16 位存储：自然 2 字节对齐，结构体内无填充。
 */
#define THING_PROPERTY_FIELDS(X) \
    X(string,  key, "", THING_KEY_MAX) \
    X(enum16,  register_type, &thing_reg_enum) \
    X(uint16,  address, 0) \
    X(enum16,  format, &thing_fmt_enum) \
    X(uint16,  little_endian, 0) \
    X(float32, rate, 1.0f) \
    X(float32, correct, 0.0f) \
    X(uint16,  bit, 0) \
    X(uint16,  precision, 0) \
    X(float32, min, 0.0f) \
    X(float32, max, 0.0f) \
    X(uint16,  has_range, 0) \
    X(uint16,  poller, 0xFFFF)
STRUCT_DEFINE(thing_property_t, THING_PROPERTY_FIELDS)
#undef THING_PROPERTY_FIELDS

/*
 * 读取块：协议规整物模型后生成的连续读取区间（如 Modbus 寄存器块）。
 *   reg   寄存器区类型（THING_REG_*）
 *   addr  起始地址
 *   len   长度（寄存器个数或位图字节数）
 */
#define THING_POLLER_FIELDS(X) \
    X(uint16, reg, 0) \
    X(uint16, addr, 0) \
    X(uint16, len, 0)
STRUCT_DEFINE(thing_poller_t, THING_POLLER_FIELDS)
#undef THING_POLLER_FIELDS

#if THING_ENABLE_EVENT || THING_ENABLE_SERVICE
/* 事件 / 服务参数（非寄存器，仅描述数据语义） */
#define THING_PARAM_FIELDS(X) \
    X(string, key, "", THING_KEY_MAX) \
    X(string, name, "", THING_NAME_MAX) \
    X(string, unit, "", THING_UNIT_MAX) \
    X(enum16, type, &thing_dtype_enum) \
    X(uint16, precision, 0)
STRUCT_DEFINE(thing_param_t, THING_PARAM_FIELDS)
#undef THING_PARAM_FIELDS
#endif

#if THING_ENABLE_EVENT
/* 事件定义 */
#define THING_EVENT_FIELDS(X) \
    X(string,  name, "", THING_KEY_MAX) \
    X(enum16,  type, &thing_event_enum) \
    X(vec_obj, params, thing_param_t)
STRUCT_DEFINE(thing_event_t, THING_EVENT_FIELDS)
#undef THING_EVENT_FIELDS
#define THING_MODEL_EVENT_FIELD(X) X(vec_obj, events, thing_event_t)
#else
#define THING_MODEL_EVENT_FIELD(X)
#endif

#if THING_ENABLE_SERVICE
/* 服务定义（params = 入参，returns = 出参） */
#define THING_SERVICE_FIELDS(X) \
    X(string,  name, "", THING_KEY_MAX) \
    X(vec_obj, params, thing_param_t) \
    X(vec_obj, returns, thing_param_t)
STRUCT_DEFINE(thing_service_t, THING_SERVICE_FIELDS)
#undef THING_SERVICE_FIELDS
#define THING_MODEL_SERVICE_FIELD(X) X(vec_obj, services, thing_service_t)
#else
#define THING_MODEL_SERVICE_FIELD(X)
#endif

/* 物模型定义（可持久化部分） */
#define THING_MODEL_FIELDS(X) \
    X(string,  id, "", THING_ID_MAX) \
    X(string,  protocol, "modbus", 16) \
    X(uint16,  refs, 0) \
    X(vec_obj, properties, thing_property_t) \
    X(vec_obj, pollers, thing_poller_t) \
    THING_MODEL_EVENT_FIELD(X) \
    THING_MODEL_SERVICE_FIELD(X)
STRUCT_DEFINE(thing_model_t, THING_MODEL_FIELDS)
#undef THING_MODEL_FIELDS
#undef THING_MODEL_EVENT_FIELD
#undef THING_MODEL_SERVICE_FIELD

/* ============================== 运行值 ============================== */

/* 数据质量 */
typedef enum {
    VALUE_Q_GOOD = 0,
    VALUE_Q_BAD = 1,
    VALUE_Q_STALE = 2,
    VALUE_Q_NOT_INIT = 3
} value_qual_t;

/* 属性运行值：时间戳 + var 值 + 质量 + 变化标记 */
typedef struct {
    uint32_t ts;
    var_t    value;
    uint8_t  qual;
    bool     dirty;
} value_t;

/* ============================== 模型解析 ============================== */

/*
 * 从 JSON 文本加载模型定义（直接 STRUCT_FROM_JSON，描述表驱动）。
 *
 * 兼容旧物模型 schema（address / format / little_endian 等字符串写法）：
 *   - register_type/format 走枚举名字表；
 *   - address 支持 "H12"/"0x1F" 等整数文本（由 struct_json 处理）。
 * 成功返回 0，失败返回 -1；model 会被重置（可重复调用）。
 */
int thing_model_from_json_text(thing_model_t *model, const char *id,
                               const char *text);

/*
 * 从文件流解析模型（路径如 "/1.json"）：直接用 STRUCT_FROM_JSON_STREAM
 * 读取，不把整个文件载入内存；读到完整 JSON 对象即成功。
 * 仅在启用文件系统（FS_ENABLE）时可用，否则返回 -1。
 */
int thing_model_from_json_file(thing_model_t *model, const char *id,
                               const char *path);

/*
 * 从扁平化字节（struct_flatten 输出）还原模型。
 * id 覆盖数据中的 id；成功返回 0，失败返回 -1。
 */
int thing_model_from_bytes(thing_model_t *model, const char *id,
                           const void *buf, uint32_t len);

/* ============================== 模型注册表 ============================== */

/*
 * 按 id 注册物模型：注册表（map_t）只保存指针，**不复制**模型内容，
 * 模型的生命周期由调用方负责；同 id 注册会覆盖旧指针。
 * 返回 0 成功；-1 表示参数非法（model 为空 / id 为空）或内存不足。
 */
int thing_model_register(thing_model_t *model);

/* 按 id 反注册：只从表中移除，不释放模型。返回 0 成功，-1 未找到 */
int thing_model_unregister(const char *id);

/* 按 id 查找模型；未注册返回 NULL */
thing_model_t *thing_model_find(const char *id);

/* 已注册模型数量 */
uint32_t thing_model_count(void);

/* 清空注册表（只清条目，不释放模型） */
void thing_model_reset(void);

/*
 * 释放并清空注册表中所有模型：对每个已注册模型执行 STRUCT_FREE +
 * ros_mem_free。仅用于模型由堆分配的场景（gateway 加载的模型池）。
 */
void thing_model_free_all(void);


#ifdef __cplusplus
}
#endif

#endif /* THING_H */
