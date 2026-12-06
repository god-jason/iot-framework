#ifndef APP_CMD_H
#define APP_CMD_H

/*
 * app_cmd.h - STM32F103CBT6 应用的命令注册入口
 *
 * 约定：应用内所有 shell 命令都在 app_cmd.c 里集中注册：
 *   组件命令  gpio（gpio_cmd_register）
 *   执行器    fan / encoder / motor / servo / stepper
 * 4G 模组只做初始化（app_ml307_init），不再注册演示命令。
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
