#ifndef APP_CMD_H
#define APP_CMD_H

/*
 * app_cmd.h - STM32F103CBT6 应用的命令注册入口
 *
 * 约定：应用内所有 shell 命令都在 app_cmd.c 里集中注册：
 *   组件命令  gpio（gpio_cmd_register）
 *   模块命令  ml307 / sim / ntp / http / net / mqtt（app_ml307_register）
 * app_main 只调用 app_cmd_register()；各模块的初始化流程不再自己注册命令。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册本应用的全部 shell 命令 */
void app_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CMD_H */
