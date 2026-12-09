#ifndef MOTOR_CMD_H
#define MOTOR_CMD_H

/* motor_cmd.h - motor 组件 roshell 命令注册 */

#include "motor.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 motor 命令（幂等）；应用在 app_cmd.c 统一调用 */
void motor_cmd_register(void);

/* 把电机实例登记到 motor 命令（内部会确保命令已注册） */
void motor_cmd_add(motor_t *motor);

#ifdef __cplusplus
}
#endif

#endif /* MOTOR_CMD_H */
