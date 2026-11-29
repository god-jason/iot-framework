#ifndef APP_CMD_H
#define APP_CMD_H

/*
 * app_cmd.h - PC 交互示例（ros-shell）的命令注册入口
 *
 * 约定：应用可见的全部 shell 命令都在 app_cmd.c 里集中注册：
 *   组件命令  fs / gpio
 *   模块命令  master（app_master.c）
 *   应用命令  quit
 * app_main 只调用 app_cmd_register()，各模块的初始化函数不再自己注册命令，
 * 这样命令表的建立顺序固定，也不会因为某条初始化路径没走到而缺命令。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册本应用的全部 shell 命令（须在 rs_platform_start 之前调用） */
void app_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H */
