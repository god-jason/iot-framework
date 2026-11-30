#ifndef VERSION_H
#define VERSION_H

/*
 * version.h - 版本 / 构建信息注册表
 *
 * 每条信息为 (name, value) 字符串对，内部用 vec_t 动态保存：
 *   - 内核版本、roshell 版本、编译时间等内置项在首次使用时自动注册
 *     （version_init）；
 *   - project / version / compiler / platform / license / copyright 由 xmake
 *     通过 PROJECT、VERSION、COMPILER、PLATFORM、LICENSE、COPYRIGHT 宏注入，
 *     同样由 version_init 统一注册；
 *   - 业务/模块可通过 version_register() 追加自己的版本信息；
 *   - version_print() 逐行输出，默认 app_main() 会调用它。
 *
 * 约束：name/value 必须是静态生命周期字符串（字面量或静态数组），本模块
 *       只保存指针，不拷贝内容。首次调用需要内核堆已初始化（ros_init 之后）。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifndef PROJECT
#define PROJECT "robotos"
#endif

#ifndef VERSION
#define VERSION "0.0.1"
#endif

#ifndef COMPILER
#define COMPILER "gcc"
#endif

#ifndef PLATFORM
#define PLATFORM "stm32"
#endif

#ifndef LICENSE
#define LICENSE     "MIT"
#endif

#ifndef COPYRIGHT
#define COPYRIGHT   "Copyright (c) 2026 zGwit Ltd., All rights reserved."
#endif

typedef struct {
    const char *name;
    const char *value;
} version_item_t;

/* 注册一条信息（同名可重复，version_get 返回首个）。返回 0 成功，-1 失败 */
int version_register(const char *name, const char *value);

/* 注册内置项（幂等；register/get/print 会自动调用） */
void version_init(void);

/* 查询：返回首个同名 value，未找到返回 NULL */
const char *version_get(const char *name);

/* 条目数量与按下标访问（越界返回 NULL） */
uint32_t version_count(void);
const version_item_t *version_item(uint32_t index);

/* 逐行打印全部信息（"name: value"），走 ros_printf */
void version_print(void);

/*
 * 格式化全部信息到 buf（snprintf 语义，保证以 '\0' 结尾）。
 * 返回写入字符数（不含结尾 '\0'）；参数非法返回 -1。
 */
int version_format(char *buf, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* VERSION_H */
