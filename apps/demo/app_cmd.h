#ifndef APP_CMD_H
#define APP_CMD_H

/*
 * app_cmd.h - 演示应用（ros-demo）的命令注册入口
 *
 * 约定：应用内所有 shell 命令都在 app_cmd.c 里集中注册，app_main 只调用
 * app_cmd_register()；各组件的 *_cmd_register() 也在这里统一调用，
 * 避免命令注册散落在各模块的初始化函数里、顺序不可控。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册本应用的全部 shell 命令（可重复调用，内部只在首次生效） */
void app_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H */
