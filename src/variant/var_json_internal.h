/*
 * var_json_internal.h - var_json / var_json_stream 共享的内部声明
 *
 * JSON 基础原语已移到 json.h/json.c；本头保留 var 模块使用的深度别名，
 * 只供 src/variant 内部使用。
 */

#ifndef VAR_JSON_INTERNAL_H
#define VAR_JSON_INTERNAL_H

#include "json.h"

#ifndef VAR_JSON_MAX_DEPTH
#define VAR_JSON_MAX_DEPTH  JSON_MAX_DEPTH
#endif

#endif /* VAR_JSON_INTERNAL_H */
