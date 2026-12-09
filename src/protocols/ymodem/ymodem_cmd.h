#ifndef YMODEM_CMD_H
#define YMODEM_CMD_H

/*
 * ymodem_cmd.h - YMODEM 相关的 roshell 命令
 *
 *   rz [path]  接收一个文件（YMODEM 接收端）。不给 path 时使用对端 block0
 *              里的文件名，写入当前工作目录；给 path 时写到指定路径。
 *   sz <path>  发送一个文件（YMODEM 发送端），文件名取 basename。
 *
 * 命令运行期间会话进入 raw 模式：不回显、不做行编辑、不分派命令，
 * 字节流独占给协议；传输结束退出 raw 并恢复提示符。
 */

#include "roshell.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 rz/sz 命令（幂等）；应用在 app_cmd.c 统一调用 */
int ymodem_cmd_register(void);

#ifdef __cplusplus
}
#endif

#endif /* YMODEM_CMD_H */
