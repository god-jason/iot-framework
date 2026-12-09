/*
 * terminal.h - 极简行式终端 + 异步命令任务池
 *
 * 命令全部走 src/common/common/command/command.h 的 cmd_t + 全局 s_cmd_table，
 * 本模块负责：行解析、stdio 绑定、prompt、tick 循环、异步任务池。
 *
 * 运行方式（对外接口）：
 *   terminal_tick()   协作式：ROS 任务每 tick 调一次，非阻塞；一次把输入流里
 *                     可用数据按行切分并逐行执行（支持一次输入多行脚本），
 *                     同时驱动全部异步 job。典型用法：
 *                       while (terminal_tick(&term)) ros_sleep_ms(1);
 *                     返回 false 表示终端已停止（exit / terminal_stop）
 *                     或输入已关闭（EOF）。
 *
 * 多行脚本：
 *   输入流里一次到达多行（粘贴 / 上位机脚本）时，tick 会在同一帧内按行依次执行；
 *   也可以用 terminal_exec_script() 直接把字符串脚本交给终端逐行执行。
 *
 * 异步任务（job）：
 *   持续命令（cmd->on_tick != NULL 或 on_start 设了 ctx->deadline）启动后
 *   占一个 job 槽位，返回 1..TERMINAL_JOB_MAX 的 job id。
 *   terminal_tick 每轮驱动全部活跃 job。
 *   多个持续命令可以同时跑（异步），互不干扰。
 *
 * job 操作：
 *   terminal_job_pause/resume/stop(term, id)
 *   terminal_jobs_dump(term, out)
 *   terminal_current() 供内置命令访问最近一次 init 的终端实例。
 */

#ifndef TERMINAL_H
#define TERMINAL_H

#include "stream.h"
#include "command.h"

#include <stdbool.h>
#include <stdint.h>

/* 单行缓冲长度（含结尾 '\0'） */
#ifndef TERMINAL_LINE_MAX
#define TERMINAL_LINE_MAX    128U
#endif
/* 提示符长度 */
#ifndef TERMINAL_PROMPT_MAX
#define TERMINAL_PROMPT_MAX  32U
#endif
/* 同时运行的异步命令上限 */
#ifndef TERMINAL_JOB_MAX
#define TERMINAL_JOB_MAX     4U
#endif

/* 异步命令任务槽 */
typedef struct {
    const cmd_t *cmd;      /* 命令描述指针（来自 cmd_find，必须存活） */
    cmd_ctx_t    ctx;      /* 跨 tick 保持的命令上下文 */
    bool         used;     /* 槽位是否有效 */
} term_job_t;

/* terminal 实例 */
typedef struct {
    stream_t       *in;             /* 输入流（命令行） */
    stream_t       *out;            /* 输出流（prompt / 命令输出） */
    char            prompt[TERMINAL_PROMPT_MAX];
#ifdef FS_ENABLE
    char            cwd[CMD_CWD_MAX];   /* 当前工作目录（供 fs 等命令使用） */
#endif
    char            line[TERMINAL_LINE_MAX];
    uint32_t        line_len;       /* 当前行已累积字节数（tick 非阻塞读用） */
    bool            running;
    bool            prompt_shown;   /* 本轮 prompt 是否已输出 */
    term_job_t      jobs[TERMINAL_JOB_MAX];
} terminal_t;

/*
 * 初始化：
 *   - cmd_table_init() + cmd_builtin_register()（仅首次）
 *   - 记录 term 为 terminal_current()
 * app 层可以先 cmd_register 自己的命令，再 terminal_init。
 * in / out 可以是同一个流（控制台），也可以分离（如管道输入 + 日志输出）。
 */
int  terminal_init(terminal_t *term, stream_t *in, stream_t *out,
                   const char *prompt);

/* 清理（停止所有 job，不关闭流） */
void terminal_deinit(terminal_t *term);

/*
 * 执行一行命令
 *
 * 返回值：
 *   > 0  启动了一个持续命令，返回 job id（1..TERMINAL_JOB_MAX）
 *     0  一次性命令正常完成 / 空行
 *  <  0  错误（-1 未知命令，其它为命令返回码）
 *
 * exit 命令（返回 -999）内部转为 terminal_stop 并返回 0。
 */
int  terminal_exec_line(terminal_t *term, char *line);

/*
 * terminal_tick - 协作式一帧（对外接口）
 *
 * 一次调用内：
 *   1) 驱动全部异步 job；
 *   2) 把输入流里当前可用的字节读完，按 '\n' 切行逐行执行
 *      （一次输入多行脚本会在本帧内依次执行）；
 *   3) 空闲时输出 prompt。
 *
 * 返回 false 表示终端已停止（exit / terminal_stop）或输入已关闭（EOF），
 * 调用方可以退出循环；否则返回 true。
 */
bool terminal_tick(terminal_t *term);

/*
 * terminal_exec_script - 执行字符串脚本（多行）
 *
 * 内部用 string_stream 包装 script，按行读取后交给 terminal_exec_line；
 * 空行忽略；某行 exit 会终止后续行。返回最后一个负返回码，全部成功返回 0。
 */
int  terminal_exec_script(terminal_t *term, const char *script);

/* 从其它任务请求终端退出 */
void terminal_stop(terminal_t *term);

/* ============================== 异步任务 ============================== */

/* 最近一次 terminal_init 的实例（无则 NULL）；供内置命令访问 */
terminal_t *terminal_current(void);

/* 活跃 job 个数 */
int  terminal_job_count(const terminal_t *term);

/* 按索引取 job id（1..TERMINAL_JOB_MAX），无则 0 */
int  terminal_job_id_at(const terminal_t *term, uint32_t index);

/* 暂停 / 恢复 / 停止指定 job；返回 0 成功，-1 无此 job */
int  terminal_job_pause(terminal_t *term, int id);
int  terminal_job_resume(terminal_t *term, int id);
int  terminal_job_stop(terminal_t *term, int id);

/* 打印 job 列表（ID / 命令名 / 状态 / 剩余毫秒） */
void terminal_jobs_dump(terminal_t *term, stream_t *out);

#ifdef __cplusplus
}
#endif

#endif /* TERMINAL_H */
