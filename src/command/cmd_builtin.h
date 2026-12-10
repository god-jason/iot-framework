/*
 * cmd_builtin.h - terminal 内建命令集合（通过 cmd_register 注册）
 *
 * 命令名：help / ver / date / gpio / echo / ps / kill / pause / resume / mem / state / log / sleep / wait / exit
 */

#ifndef CMD_BUILTIN_H
#define CMD_BUILTIN_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 一次性把内建命令全注册进 cmd_table。返回 0 成功 */
int cmd_builtin_register(void);

/* 统计内建命令数量（调试 / 迭代用） */
uint32_t cmd_builtin_count(void);

#ifdef __cplusplus
}
#endif

#endif /* CMD_BUILTIN_H */
