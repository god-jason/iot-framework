/*
 * struct_internal.h - struct_json / struct_flatten 共用的小工具
 */

#ifndef STRUCT_INTERNAL_H
#define STRUCT_INTERNAL_H

#include "struct.h"

/* 标量类型的字节宽度（字符串/对象/数组返回 0） */
static inline uint16_t st_type_size(var_e type)
{
    switch (type) {
    case VAR_BOOL:
    case VAR_INT8:
    case VAR_UINT8:   return 1U;
    case VAR_INT16:
    case VAR_UINT16:  return 2U;
    case VAR_INT32:
    case VAR_UINT32:
    case VAR_FLOAT32: return 4U;
    case VAR_INT64:
    case VAR_UINT64:
    case VAR_FLOAT64: return 8U;
    default:          return 0U;
    }
}

/* 取字段的子描述表：静态表优先，其次惰性函数（STRUCT_DEFINE 生成类型） */
static inline const st_desc_t *st_field_child(const st_field_t *f)
{
    if (f->child != NULL) {
        return f->child;
    }
    return (f->child_fn != NULL) ? f->child_fn() : NULL;
}

#endif /* STRUCT_INTERNAL_H */
