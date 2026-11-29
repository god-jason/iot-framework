#ifndef NET_CMD_H
#define NET_CMD_H

/*
 * net_cmd.h - net 组件 roshell 命令注册（ping）
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 net 相关命令（ping）到 roshell 全局命令表（幂等）；
 * 由应用在 app_cmd.c 统一调用。返回 0 成功，-1 失败。 */
int net_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* NET_CMD_H */
