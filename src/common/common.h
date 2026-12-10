#ifndef COMMON_H
#define COMMON_H

/*
 * common.h - 基础组件与标准库统一入口
 *
 * 聚合通用能力：
 *   - 标准库：stdint.h / stddef.h / stdbool.h / string.h / stdlib.h
 *   - 基础组件：log / strings / list / fsm / queue / ringbuf / var / var_json / json
 *
 * src 之外的代码包含 ros.h（或直接包含本文件）即可使用上述接口，
 * 无需再逐个包含基础组件的头文件。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "log.h"      /* 内核日志宏 LOG_DEBUG/I/W/E */
#include "ros_mem.h"  /* ros_mem_*：malloc/free 重定向目标 */

/* 整体关闭重定向时，同步关闭 strings.h 中的同名宏 */
#ifdef COMMON_NO_LIBC_REDIRECT
#ifndef STRINGS_NO_LIBC_REDIRECT
#define STRINGS_NO_LIBC_REDIRECT
#endif
#endif

#include "strings.h"  /* 通用字符串处理 */
#include "list.h"     /* 侵入式双向链表 */
#include "map.h"      /* 定长字符串键映射表 */
#include "vec.h"      /* 变长数组 */
#include "fsm.h"      /* 表驱动状态机 */
#include "queue.h"    /* 定长 FIFO 队列 */
#include "ringbuf.h"  /* 字节环形缓冲 */
#include "var.h"      /* 通用值容器（bool/int/float/string/array/object） */
#include "var_json.h" /* var_t 与 JSON 互转 */

/*
 * 标准库同名接口重定向（默认开启）
 *
 * 业务代码可以继续写 malloc/calloc/realloc/free/printf/puts/putchar/
 * getchar/gets/scanf，实际调用工程实现，避免混入 libc 堆和 newlib stdio：
 *   malloc/calloc/realloc/free → ros_mem_*
 *   printf/puts/putchar/getchar/gets/scanf → ros_*（当前任务 stdio）
 *   其中 gets 用 sizeof(buf) 推导容量，仅适用于数组缓冲。
 *
 * 注意：
 *   - ros_mem_* 分配的内存必须由 ros_mem_free 释放（宏已保证成对）；
 *   - printf/puts 等走任务 stdio，调度器/平台 stdio 初始化前调用会落到
 *     null io（输出被丢弃），需要更早输出请直接用平台接口；
 *   - 需要保留标准库原名时，在包含本头文件前定义 COMMON_NO_LIBC_REDIRECT。
 *   - sprintf/snprintf/strdup 的重定向在 strings.h 中定义。
 */
#ifndef COMMON_NO_LIBC_REDIRECT
#define malloc  ros_mem_malloc
#define calloc  ros_mem_calloc
#define realloc ros_mem_realloc
#define free    ros_mem_free
#define printf  ros_printf
#define puts    ros_puts
#define putchar ros_putchar
#define getchar ros_getchar
#define gets    ros_gets
#define scanf   ros_scanf
#define vsnprintf str_vsnprintf
#define snprintf  str_snprintf
#define sprintf   str_sprintf
#define strdup    str_dup
#endif

#endif /* COMMON_H */
