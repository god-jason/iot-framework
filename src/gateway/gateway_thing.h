/*
 * gateway_thing.h - 物模型（全局共享池）与属性解码
 *
 * 物模型与运行值分离：
 *   gateway_model_t    模型定义：def.props（属性定义）+ 运行期 pollers（读请求，
 *                 由属性表计算生成，不参与持久化）；全局 s_models
 *                 （map: model_id -> gateway_model_t*）按 id 只存一份，
 *                 同型号设备共用（引用计数）。
 *   gateway_value_t    运行值：时间戳 + var_t 值 + 质量 + 变化标记；
 *                 存在设备侧 map_t values（key = 属性名）。
 *
 * 物模型定义体（gateway_model_def_t）由 src/variant/struct.h 的 STRUCT_DEFINE 生成，
 * 同一份描述表（*_desc）用于：
 *   - 二进制扁平化 / 还原（struct_flatten）；
 *   - 字段默认值与动态字段释放（STRUCT_DEFAULTS / STRUCT_FREE）。
 * JSON 加载保持既有 schema（"properties" / "register" / "address" /
 * "format" 等字符串写法），仍由本模块的手工解析器处理，保证已有
 * 物模型文件（如 gw/demo-meter.json）不变。
 */

#ifndef GATEWAY_THING_H
#define GATEWAY_THING_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "vec.h"
#include "struct.h"
#include "gateway_config.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 寄存器类型（与物模型 register 字段一致） */
typedef enum {
    GATEWAY_REG_COIL = 1,
    GATEWAY_REG_DISCRETE = 2,
    GATEWAY_REG_HOLDING = 3,
    GATEWAY_REG_INPUT = 4
} gateway_reg_t;

/* 数据格式（与物模型 format 字段一致） */
typedef enum {
    GATEWAY_FMT_U16 = 0,
    GATEWAY_FMT_I16,
    GATEWAY_FMT_U32,
    GATEWAY_FMT_I32,
    GATEWAY_FMT_F32,
    GATEWAY_FMT_F64,
    GATEWAY_FMT_U8,
    GATEWAY_FMT_I8,
    GATEWAY_FMT_BCD
} gateway_fmt_t;

/* 数据质量 */
typedef enum {
    GATEWAY_Q_GOOD = 0,
    GATEWAY_Q_BAD = 1,
    GATEWAY_Q_STALE = 2,
    GATEWAY_Q_NOT_INIT = 3
} gateway_qual_t;

/*
 * 一次协议级读请求（物模型 pollers[]，或按属性自动合并生成）。
 * len 默认 1；addr/len 的字节序由 struct_flatten 决定（本机字节序）。
 */
#define GATEWAY_POLLER_FIELDS(X) \
    X(uint8,  reg, 0) \
    X(uint16, addr, 0) \
    X(uint16, len, 1)
STRUCT_DEFINE(gateway_poller_t, GATEWAY_POLLER_FIELDS)
#undef GATEWAY_POLLER_FIELDS

/*
 * 属性定义（模型内，运行期只读；多设备共享）。
 * 默认值与旧手工解析保持一致：rate=1、precision=0、poller=0xFFFF（未分配）。
 */
#define GATEWAY_PROPERTY_FIELDS(X) \
    X(string,  key, "", GATEWAY_KEY_MAX) \
    X(uint8,   reg, 0) \
    X(uint16,  addr, 0) \
    X(uint8,   fmt, 0) \
    X(bool,    le, false) \
    X(float32, rate, 1.0f) \
    X(float32, correct, 0.0f) \
    X(uint8,   bit, 0) \
    X(uint8,   precision, 0) \
    X(float32, min, 0.0f) \
    X(float32, max, 0.0f) \
    X(bool,    has_range, false) \
    X(uint16,  poller, 0xFFFF)
STRUCT_DEFINE(gateway_property_t, GATEWAY_PROPERTY_FIELDS)
#undef GATEWAY_PROPERTY_FIELDS

/* 物模型定义（可持久化部分）：不含读请求 pollers。
 * pollers 完全由属性表计算生成，属于运行期数据，不参与 JSON / flatten。 */
#define GATEWAY_MODEL_FIELDS(X) \
    X(string,  id, "", GATEWAY_ID_MAX) \
    X(string,  protocol, "modbus", 16) \
    X(uint8,   refs, 0) \
    X(vec_obj, props, gateway_property_t)
STRUCT_DEFINE(gateway_model_def_t, GATEWAY_MODEL_FIELDS)
#undef GATEWAY_MODEL_FIELDS

/* 物模型：定义体 + 运行期计算出的读请求；设备通过指针引用 */
typedef struct gateway_model {
    gateway_model_def_t def;
    vec_t               pollers;   /* 由 build_pollers() 计算生成 */
} gateway_model_t;

/* 属性运行值（设备 map 的 value） */
typedef struct {
    uint32_t ts;
    var_t    value;           /* VAR_INT32 / VAR_FLOAT32 */
    uint8_t  qual;
    bool     dirty;
} gateway_value_t;

/* ============================== 模型池（全局单例） ============================== */

gateway_model_t *gateway_model_find(const char *model_id);

/*
 * 从 var_t（已解析的中间表示）建立模型；同 id 已存在时覆盖其内容，
 * 返回模型指针；失败返回 NULL。
 *
 * 文本/文件/二进制三条加载路径最终都汇聚到这里：app 层负责
 * 把 JSON 或 config 字节流反序列化成 var_t，核心层不再做 IO。
 */
gateway_model_t *gateway_model_from_var(const char *product_id, const var_t *root);

/* 引用计数 -1；归零时从池中删除并释放 */
void gateway_model_release(gateway_model_t *model);

/* 清空整个模型池（重新加载配置前调用） */
void gateway_model_reset(void);

/* 池中模型个数 */
uint32_t gateway_model_count(void);

/* ============================== JSON 文本 / 文件 ============================== */

/*
 * 从 JSON 文本建立模型（兼容旧 schema：properties/register/address/format）。
 * 内部用 ros_mem 分配临时字符串区，返回后无需调用方保留文本。
 * 失败返回 NULL。
 */
gateway_model_t *gateway_model_from_json_text(const char *product_id,
                                              const char *text);

/*
 * 从文件读取 JSON 文本并建立模型（如 "/gw/m1.json"）。
 * 仅在启用文件系统（FS_ENABLE）时可用，否则返回 NULL。
 * 文件超过 GATEWAY_JSON_MAX-1 字节时按解析失败处理。
 */
gateway_model_t *gateway_model_from_json_file(const char *product_id,
                                              const char *path);

/* ============================== 二进制扁平数据 ============================== */

/*
 * 计算模型扁平化所需字节数。成功返回 ST_OK 并写 *size；
 * 参数非法或字段配置错误返回负的 ST_ERR_*。
 */
int gateway_model_flatten_size(const gateway_model_t *model, uint32_t *size);

/*
 * 把模型扁平化为一段连续字节（struct_flatten，本机字节序）。
 * 成功返回写入字节数；容量不足返回 ST_ERR_RANGE。
 */
int gateway_model_flatten(const gateway_model_t *model, void *buf, uint32_t cap);

/*
 * 从扁平数据还原模型并登记到模型池（同 id 复用原对象，保留 refs）。
 * product_id 会覆盖数据里的 id；refs 不采用数据中的值。
 * 成功返回模型指针；数据不完整/格式不符返回 NULL。
 */
gateway_model_t *gateway_model_from_flatten(const char *product_id,
                                            const void *buf, uint32_t len);

/* ============================== 解码 ============================== */

uint16_t gateway_thing_fmt_regs(uint8_t fmt);

/*
 * 解码一个属性：
 *   poller : 属性所属轮询器（提供起始地址）
 *   regs   : poller 起始地址处的原始寄存器数组
 *   out    : 工程值（已乘 rate、加 correct；precision 留到上报时处理）
 * 返回 0 成功；-1 越界；-2 编码不支持。
 */
int gateway_point_decode(const gateway_property_t *prop, const gateway_poller_t *poller,
                    const uint16_t *regs, uint16_t nregs, float *out);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_THING_H */
