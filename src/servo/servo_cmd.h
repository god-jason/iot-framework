#ifndef SERVO_CMD_H
#define SERVO_CMD_H

/* servo_cmd.h - servo 组件 roshell 命令注册 */

#include "servo.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 servo 命令（幂等）；应用在 app_cmd.c 统一调用 */
void servo_cmd_register(void);

/* 把舵机实例登记到 servo 命令（内部会确保命令已注册） */
void servo_cmd_add(servo_t *servo);

#ifdef __cplusplus
}
#endif

#endif /* SERVO_CMD_H */
