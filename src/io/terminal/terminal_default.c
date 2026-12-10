/*
 * terminal_default.c - 默认终端单例
 *
 * 只保存一个 terminal_t；init/tick/deinit 都由应用任务直接调用，
 * 不创建独立任务。
 */

#include "terminal_default.h"

#include "ros.h"
#include "terminal.h"

static terminal_t s_term;
static bool s_inited;

int terminal_default_init(stream_t *io)
{
    if (io == NULL) {
        return -1;
    }
    if (s_inited) {
        return 0;
    }
    if (terminal_init(&s_term, io, io, "> ") != 0) {
        return -1;
    }
    s_inited = true;
    return 0;
}

void terminal_default_tick(void)
{
    if (!s_inited) {
        return;                             /* 未初始化：空操作 */
    }
    if (!terminal_tick(&s_term)) {
        ros_stop();                         /* exit / 输入关闭：停止调度器 */
    }
}

void terminal_default_deinit(void)
{
    if (!s_inited) {
        return;
    }
    terminal_deinit(&s_term);
    s_inited = false;
}
