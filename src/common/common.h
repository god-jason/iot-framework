#ifndef COMMON_H
#define COMMON_H

/*
 * common.h - 基础组件统一入口
 *
 * 聚合通用能力：
 *   - 标准库替代：libc.h（malloc/printf/strtol 等宏重定向）
 *   - 基础组件：log / list / map / vec / fsm / queue / ringbuf / var / var_json
 *
 * 标准库同名接口的重定义集中在 src/libc/libc.h，本文件只负责转发。
 * 需要保留标准库原名时，在包含本头文件前定义 COMMON_NO_LIBC_REDIRECT
 * 或 LIBC_NO_REDIRECT。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "libc/libc.h"     /* 标准库替代层与同名宏重定向 */
#include "log.h"      /* 内核日志宏 LOG_DEBUG/I/W/E */
#include "list.h"     /* 侵入式双向链表 */
#include "map.h"      /* 定长字符串键映射表 */
#include "vec.h"      /* 变长数组 */
#include "fsm.h"      /* 表驱动状态机 */
#include "queue.h"    /* 定长 FIFO 队列 */
#include "ringbuf.h"  /* 字节环形缓冲 */
#include "var.h"      /* 通用值容器（bool/int/float/string/array/object） */
#include "var_json.h" /* var_t 与 JSON 互转 */

#endif /* COMMON_H */
