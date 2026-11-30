/*
 * gateway_thing.h - 物模型（全局共享池）与属性解码
 *
 * 物模型与运行值分离：
 *   gateway_model_t    模型定义：vec_t props（属性定义）+ vec_t pollers（读请求）；
 *                 全局 s_models（map: model_id -> gateway_model_t*）按 id 只存一份，
 *                 同型号设备共用（引用计数）。
 *   gateway_value_t    运行值：时间戳 + var_t 值 + 质量 + 变化标记；
 *                 存在设备侧 map_t values（key = 属性名）。
 */

#ifndef GATEWAY_THING_H
#define GATEWAY_THING_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "vec.h"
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

/* 一次协议级读请求（物模型 pollers[]，或按属性自动合并生成） */
typedef struct {
    uint8_t  reg;             /* gateway_reg_t */
    uint16_t addr;
    uint16_t len;
} gateway_poller_t;

/* 属性定义（模型内，运行期只读；多设备共享） */
typedef struct {
    char     key[GATEWAY_KEY_MAX];
    uint8_t  reg;
    uint16_t addr;
    uint8_t  fmt;
    bool     le;
    float    rate;
    float    correct;
    uint8_t  bit;
    uint8_t  precision;
    float    min, max;
    bool     has_range;
    uint16_t poller;          /* 归属 poller 下标 */
} gateway_property_t;

/* 物模型：全局唯一，设备通过指针引用 */
typedef struct gateway_model {
    char    id[GATEWAY_ID_MAX];
    char    protocol[16];
    uint8_t refs;             /* 引用设备数 */
    vec_t   pollers;          /* gateway_poller_t */
    vec_t   props;            /* gateway_property_t */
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

/* 解析物模型 JSON；同 id 已存在时覆盖其内容，返回模型指针；失败返回 NULL */
gateway_model_t *gateway_model_load(const char *model_id, const char *json, uint32_t len);

/*
 * 从已解析的 var_t 建立模型（不接管 root 的所有权，调用方负责 var_free）。
 * 文本与文件两条加载路径共用这一份实现。
 */
gateway_model_t *gateway_model_from_var(const char *product_id, const var_t *root);

/*
 * 从文件读取物模型：内部走 var_json_file 的 var_from_json_file()
 * （VFS 读文件 + var 解析），字符串落在调用方传入的内存池里。
 */
gateway_model_t *gateway_model_load_file(const char *product_id, const char *path);

/* 引用计数 -1；归零时从池中删除并释放 */
void gateway_model_release(gateway_model_t *model);

/* 清空整个模型池（重新加载配置前调用） */
void gateway_model_reset(void);

/* 池中模型个数 */
uint32_t gateway_model_count(void);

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
