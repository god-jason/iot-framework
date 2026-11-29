#ifndef ENCODER_CMD_H
#define ENCODER_CMD_H

/* encoder_cmd.h - encoder 组件 roshell 命令注册 */

#include "encoder.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 encoder 命令（幂等）；应用在 app_cmd.c 统一调用 */
void encoder_cmd_register(void);

/* 把编码器实例登记到 encoder 命令（内部会确保命令已注册） */
void encoder_cmd_add(encoder_t *enc);

#ifdef __cplusplus
}
#endif

#endif /* ENCODER_CMD_H */
