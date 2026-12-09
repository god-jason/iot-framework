#ifndef STEPPER_CMD_H
#define STEPPER_CMD_H

/* stepper_cmd.h - stepper 组件 roshell 命令注册 */

#include "stepper.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 stepper 命令（幂等）；应用在 app_cmd.c 统一调用 */
void stepper_cmd_register(void);

/* 把步进电机实例登记到 stepper 命令（内部会确保命令已注册） */
void stepper_cmd_add(stepper_t *st);

#ifdef __cplusplus
}
#endif

#endif /* STEPPER_CMD_H */
