/*
 * gateway_thing.h - 网关侧物模型（全局共享池）+ 读取块计算
 *
 * 物模型定义（属性 / 事件 / 服务）与二进制寄存器编解码已下沉到 src/thing：
 *   thing_model_t   定义体（STRUCT_DEFINE 生成，可 JSON / var_t / flatten）
 *   modbus_property_decode()      寄存器/位图 -> 工程值
 *   modbus_property_encode()      工程值 -> 寄存器/位图
 *
 * 本模块只保留网关相关内容：
 *   gateway_model_t     thing_model_t def + 运行期 pollers（读请求，
 *                      由属性表计算生成，不参与持久化）；全局 s_models
 *                      （map: model_id -> gateway_model_t*）按 id 只存一份，
 *                      同型号设备共用（引用计数）。
 *   gateway_value_t     运行值：时间戳 + var_t 值 + 质量 + 变化标记；
 *                      存在设备侧 map_t values（key = 属性名）。
 *
 * JSON 加载直接走 thing 模块的 STRUCT_FROM_JSON（"properties" / "register_type" /
 * "address" / "format" / "little_endian" 等键与成员名一致）。
 */

#ifndef GATEWAY_THING_H
#define GATEWAY_THING_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "vec.h"
#include "struct.h"
#include "thing.h"
#include "gateway_config.h"

#ifdef __cplusplus
extern "C" {
#endif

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

/* 物模型：定义体 + 运行期计算出的读请求；设备通过指针引用 */
typedef struct gateway_model {
    thing_model_t def;
    vec_t             pollers;   /* 由 build_pollers() 计算生成 */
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
 * 从 JSON 文本建立模型（schema 键与 thing_property_t 成员名一致）。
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

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_THING_H */
