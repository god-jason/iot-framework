/*
 * struct_flatten.h - 含变长字段的结构体扁平化 / 还原
 * ============================================================================
 *
 * 把 st_desc_t 描述的复杂结构体（可含 vec / vec_obj）编码为一段连续字节：
 *   - 字段按描述表顺序排列；
 *   - 标量、字符串、定长数组直接拷贝原始字节；
 *   - vec / vec_obj 之前写 uint16_t 实际元素个数，随后跟元素数据；
 *   - 嵌套结构体（obj、arr_obj 元素、vec_obj 元素）递归处理。
 *
 * 编码使用本机字节序，适用于本机持久化，或收发两端字节序一致的场景。
 *
 * 约定：
 *   - 源结构体中的 vec 必须是有效状态（vec_init 过）；
 *   - 还原前目标结构体必须清零或已释放动态字段（同 STRUCT_FROM_JSON）；
 *   - 还原会按数据中的长度重建 vec 存储（ros_mem 分配）。
 *
 * 映射到寄存器数组（如 Modbus 保持寄存器）时建议：
 *   1) 结构尽量简单，避免多层嵌套和多组变长字段；
 *   2) vec / vec_obj 尽量只保留一个；
 *   3) 该变长字段放在结构体最后。
 * 变长字段前的 uint16_t 个数会使其后字段的偏移随数据长度浮动，只有放在
 * 末尾，前面字段的寄存器地址才是固定可寻址的。
 */

#ifndef STRUCT_FLATTEN_H
#define STRUCT_FLATTEN_H

#include <stdint.h>

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 计算扁平化所需字节数。
 * 成功返回 ST_OK 并写 *size；参数非法或字段配置错误返回负错误码。
 */
int struct_flatten_size(const st_desc_t *desc, const void *obj, uint32_t *size);

/*
 * 把结构体扁平化到 buf。
 * 成功返回写入的字节数；参数非法返回 ST_ERR_PARAM，
 * 容量不足返回 ST_ERR_RANGE。
 */
int struct_flatten(const st_desc_t *desc, const void *obj,
                   void *buf, uint32_t cap);

/*
 * 从扁平数据还原结构体。
 * len 为数据字节数。成功返回消耗的字节数（等于 len）；
 * 数据不完整、格式不符或尾部有多余字节返回 ST_ERR_PARSE；
 * 参数非法返回 ST_ERR_PARAM。
 */
int struct_unflatten(const st_desc_t *desc, void *obj,
                     const void *buf, uint32_t len);

#ifdef __cplusplus
}
#endif

#endif /* STRUCT_FLATTEN_H */
