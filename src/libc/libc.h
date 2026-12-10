#ifndef LIBC_H
#define LIBC_H

/*
 * libc.h - 标准库替代层入口
 *
 * 将工程内实现的字符串/格式化/数值转换接口，以及内核的堆和 stdio 封装，
 * 统一映射为标准库名字，业务代码按 C 库习惯书写即可。
 *
 * 实现来源：
 *   strings.h / strconv.h   libc_* 字符串与数值转换
 *   libc/mem.h               ros_mem_* 堆
 *   ros_io.h                ros_printf / ros_gets 等任务 stdio
 *
 * 约定：
 *   - 宏映射只在包含本头文件后生效；系统头已在文件顶部包含，后续重复
 *     包含会被头文件保护跳过，不会与宏产生声明冲突；
 *   - sprintf/gets 没有容量参数，分别用 sizeof(buf) 推导，仅适用于数组；
 *   - strdup/itoa/utoa 的内存由 ros_mem_malloc 提供，必须成对释放；
 *   - 需要保留标准库原名时，在包含本头文件前定义 LIBC_NO_REDIRECT
 *     （兼容旧名 COMMON_NO_LIBC_REDIRECT / STRINGS_NO_LIBC_REDIRECT）。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "mem.h"
#include "ros_io.h"
#include "io.h"
#include "strings.h"
#include "strconv.h"

#if defined(COMMON_NO_LIBC_REDIRECT) || defined(STRINGS_NO_LIBC_REDIRECT)
#ifndef LIBC_NO_REDIRECT
#define LIBC_NO_REDIRECT
#endif
#endif

#ifndef LIBC_NO_REDIRECT

/* ---------------------------- 堆 ---------------------------- */
#define malloc  ros_mem_malloc
#define calloc  ros_mem_calloc
#define realloc ros_mem_realloc
#define free    ros_mem_free

/* ------------------------- stdio（任务流） ------------------------- */
#define printf  libc_printf
#define puts    libc_puts
#define putchar libc_putchar
#define getchar libc_getchar
#define scanf   libc_scanf
#define gets    libc_gets

/* ----------------------- 字符串/格式化 ----------------------- */
#define vsnprintf libc_vsnprintf
#define snprintf  libc_snprintf
#define sprintf   libc_sprintf
#define strdup    libc_dup

/* ------------------------- 数值转换 ------------------------- */
#define strtol   libc_strtol
#define strtoul  libc_strtoul
#define strtoll  libc_strtoll
#define strtoull libc_strtoull
#define strtod   libc_strtod
#define strtof   libc_strtof
#define atoi     libc_atoi
#define atol     libc_atol
#define atoll    libc_atoll
#define atof     libc_atof
#define itoa     libc_itoa
#define utoa     libc_utoa

#endif /* LIBC_NO_REDIRECT */

#endif /* LIBC_H */
