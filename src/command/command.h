/*
 * command.h - 持续命令框架 / 命令表注册
 *
 * 把"一次性 terminal 命令"和"跨 tick 的持续命令"统一到 cmd_t 一张表：
 *   - on_start 必选：(ctx, args) 顺序，ctx 提供 out 输出流与 deadline 等状态；
 *   - on_tick  可选：命令运行中每 tick 驱动一次，返回 1 表示本 tick 到期；
 *   - on_pause / on_resume 可选：命令停放/恢复；
 *   - on_stop  可选：清理资源；
 *
 * 命令表：
 *   map_t s_cmd_table 全局；cmd_register(cmd) 注册；同名覆盖。
 *   terminal 端只需查 cmd_find() 然后 cmd_run()。
 */

#ifndef COMMAND_H
#define COMMAND_H

#include <stdbool.h>
#include <stdint.h>

#include "stream.h"
#include "ros_io.h"
#include "map.h"

#ifdef __cplusplus
extern "C" {
#endif

/* exit 命令返回码：调用方据此退出会话（不当作普通错误） */
#define CMD_EXIT_RC (-999)

/*
 * FS 命令（fs_cmd）需要命令上下文携带工作目录。
 * 构建系统在启用文件系统时统一定义 FS_ENABLE（所有共享 cmd_ctx_t 的目标
 * 必须一致，否则结构体布局不同）。
 */
#ifdef FS_ENABLE
#ifndef CMD_CWD_MAX
#define CMD_CWD_MAX 128U
#endif
#endif

/* ctx 状态 */
typedef enum {
    CMD_STATE_IDLE = 0,
    CMD_STATE_RUNNING,
    CMD_STATE_PAUSED,
    CMD_STATE_FINISHED,
} cmd_state_t;

/*
 * cmd_printf - 命令统一输出版
 *
 *   写 ctx->out；ctx 或 ctx->out 为空时退回 ros_stdio()。
 *   用法同 printf：cmd_printf(ctx, "x=%d\n", x);
 */
#define cmd_printf(ctx, ...)                                                 \
    stream_printf((((ctx) != NULL && (ctx)->out != NULL) ? (ctx)->out        \
                                                         : ros_stdio()),      \
                  __VA_ARGS__)

/* 命令执行上下文：跨 tick 存活的状态 */
typedef struct cmd_ctx {
    stream_t   *out;           /* 命令输出流（cmd_run 时取 ros_stdio()，终端里即 term->out） */
    void       *user;          /* 调用方上下文（roshell 传实例指针，terminal 为 NULL） */
#ifdef FS_ENABLE
    char        cwd[CMD_CWD_MAX]; /* 当前工作目录（固定缓冲，cmd_run_to 拷入并回写） */
#endif
    cmd_state_t state;
    uint32_t    deadline;      /* 截止 tick（ros_tick_get，毫秒） */
    uint32_t    remain;        /* 暂停时剩余毫秒 */
    bool        paused;        /* 是否停放中 */
    bool        finished;      /* 自然结束或被 stop */
    int         result;        /* 最终返回码 */
} cmd_ctx_t;

/* 命令描述 */
typedef struct cmd {
    const char *name;
    const char *desc;

    /*
     * on_start 必选。ctx 在前，args 是命令名之后的完整参数字符串，
     * 命令自己解析（用 ros_scanf / libc_split / 自解析）；
     * 输出一律写 ctx->out（不要直接 ros_printf，便于重定向到任意流）。
     * 返回 0 成功，非 0 失败（ctx 立即 FINISHED）。
     */
    int  (*on_start)(cmd_ctx_t *ctx, const char *args);

    /*
     * on_tick 可选：外部调度每 tick 驱动一次。
     * 返回 1 表示本 tick 命令已自然完成（ctx->finished=true），
     * 返回 0 表示继续跑，返回 <0 表示异常结束（ctx->result=rc）。
     * 未填 on_tick 的命令（一次性）只会经过 RUNNING → FINISHED。
     */
    int  (*on_tick)(cmd_ctx_t *ctx);

    int  (*on_pause)(cmd_ctx_t *ctx);    /* 可选 */
    int  (*on_resume)(cmd_ctx_t *ctx);   /* 可选 */
    void (*on_stop)(cmd_ctx_t *ctx);     /* 可选 */
} cmd_t;

/* ============================== 全局命令表 ============================== */

/* 命令表（map_t 持有 cmd_t*）。外部通过 cmd_register 往里塞 */
extern map_t s_cmd_table;

/* 初始化全局命令表（ros_object 里只调用一次） */
int  cmd_table_init(void);

/* 注册命令（同名覆盖）。返回 0 成功 */
int  cmd_register(const cmd_t *cmd);

/* 注销命令。返回 0 成功，-1 未找到 */
int  cmd_unregister(const char *name);

/* 查找命令（NULL 或 name 不存在返回 NULL） */
const cmd_t *cmd_find(const char *name);

/* ============================== 调度 ============================== */

/* 启动命令：init ctx → on_start → 状态机推进 */
int  cmd_run(const cmd_t *cmd, const char *args, cmd_ctx_t *ctx);

/*
 * 同 cmd_run，但显式指定命令输出流、调用方上下文与工作目录：
 *   out 为 NULL 时退回 ros_stdio()；
 *   cwd 为会话层持有的持久缓冲（可为 NULL）：cmd_run_to 先拷入 ctx->cwd，
 *   on_start 返回后再把（可能被 cd 修改的）ctx->cwd 回写到 cwd。
 *   未定义 FS_ENABLE 时 cwd / cwd_cap 被忽略。
 */
int  cmd_run_to(const cmd_t *cmd, const char *args, cmd_ctx_t *ctx,
                stream_t *out, void *user, char *cwd, uint32_t cwd_cap);

/* 暂停 / 恢复 / 停止 */
int  cmd_pause(const cmd_t *cmd, cmd_ctx_t *ctx);
int  cmd_resume(const cmd_t *cmd, cmd_ctx_t *ctx);
void cmd_stop(const cmd_t *cmd, cmd_ctx_t *ctx);

/* tick 驱动：
 *   - 有 on_tick 回调：调回调，按返回值推进状态；
 *   - 无 on_tick 回调：ctx->deadline 到期自动 finished=true；
 *   - RUNNING && !paused && now>=deadline 返回 true。
 */
bool cmd_tick(const cmd_t *cmd, cmd_ctx_t *ctx);

/* ============================== 调试 ============================== */
const char *cmd_state_name(cmd_state_t s);
void cmd_ctx_debug(const cmd_t *cmd, const cmd_ctx_t *ctx, char *buf, uint32_t cap);

/* ============================== ctx 辅助 ============================== */
void cmd_ctx_init(cmd_ctx_t *ctx);
void cmd_ctx_reset(cmd_ctx_t *ctx);

/* ============================== 参数辅助 ==============================
 *
 * cmd_t 只把命令名之后的原始参数字符串交给 on_start，命令自己解析。
 * 下面提供最常用的切分与转换（位置参数），避免每个命令重复实现。
 *
 * cmd_args_split：
 *   - 按空白（空格 / TAB / CR / LF）切分；
 *   - 双引号包裹的内容视为一个参数，引号本身被去掉；
 *   - args 拷进 buf（cap 字节）后就地切分，argv 指向 buf 内部；
 *   - 返回 token 数（0 表示无参数）。
 *
 * cmd_arg_xxx：
 *   - 解析整个字符串（必须完全消费），失败（含 NULL）返回 false。
 */
int  cmd_args_split(const char *args, char *buf, uint32_t cap,
                    char **argv, int max);

bool cmd_arg_int(const char *s, int *out);
bool cmd_arg_uint(const char *s, uint32_t *out);
bool cmd_arg_float(const char *s, float *out);

#ifdef __cplusplus
}
#endif

#endif /* COMMAND_H */
