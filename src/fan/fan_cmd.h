#ifndef FAN_CMD_H
#define FAN_CMD_H

/* fan_cmd.h - fan 组件 roshell 命令注册 */

#include "fan.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 fan 命令（幂等）；应用在 app_cmd.c 统一调用 */
void fan_cmd_register(void);

/* 把风扇实例登记到 fan 命令（内部会确保命令已注册） */
void fan_cmd_add(fan_t *fan);

#ifdef __cplusplus
}
#endif

#endif /* FAN_CMD_H */
