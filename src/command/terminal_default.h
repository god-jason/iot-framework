#ifndef TERMINAL_DEFAULT_H
#define TERMINAL_DEFAULT_H

/*
 * terminal_default.h - 默认终端单例
 *
 * 在 terminal_t 之上提供一个开箱即用的单例：
 *   terminal_default_init()   绑定输入/输出流并初始化终端；
 *   terminal_default_tick()   由调用方任务周期调用，驱动输入与异步 job；
 *   terminal_default_deinit() 停止异步 job 并清理终端。
 *
 * 不创建任务，调用方在自己的循环里 tick 即可。
 */

#include <stdbool.h>

#include "stream.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化默认终端（in/out 使用同一个流，提示符 "> "）；返回 0 成功 */
int terminal_default_init(stream_t *io);

/*
 * 驱动一帧：非阻塞读输入、执行命令并驱动异步 job。
 * 返回 false 表示终端已停止（exit / terminal_stop）或输入关闭；
 * 未初始化时返回 true（空操作）。
 */
bool terminal_default_tick(void);

/* 清理默认终端：停止所有 job，不关闭流；可重复调用 */
void terminal_default_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* TERMINAL_DEFAULT_H */
