/*
 * gateway_cmd.h - 网关调试命令注册
 *
 *   gw status / load / sample / poll / dump / report / start / stop
 */

#ifndef GATEWAY_CMD_H
#define GATEWAY_CMD_H

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 gw 命令（幂等）；返回 0 成功，-1 命令表已满 */
int gateway_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_CMD_H */
