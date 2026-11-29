#ifndef APP_CMD_H
#define APP_CMD_H

/*
 * app_cmd.h - STM32F407VET6 应用的命令注册入口
 *
 * 约定：应用内所有 shell 命令都在 app_cmd.c 里集中注册：
 *   组件命令  cfg / gpio / fs
 *   模块命令  ml307 / sim / ntp / http / net / mqtt（app_ml307_register）
 *             master / bigpub（app_master_register）
 * app_main 只调用 app_cmd_register()；各模块的初始化函数不再自己注册命令。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册本应用的全部 shell 命令（须在启动交互会话之前调用） */
void app_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H */
