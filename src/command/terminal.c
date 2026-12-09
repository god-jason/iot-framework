/*
 * terminal.c - 极简行式终端 + 异步命令任务池
 *
 * 结构：
 *   terminal_t 持有 in / out / prompt / 行缓冲 / 异步任务池 jobs[]。
 *   命令全部走 cmd_t + 全局 s_cmd_table（cmd_builtin_register 注册内置命令）。
 *
 * 执行路径：
 *   terminal_tick
 *     ├─ 驱动 jobs[]（cmd_tick），finished 后 cmd_stop + 释放槽位
 *     ├─ 非阻塞读输入流字节，拼成一行交给 terminal_exec_line
 *     └─ terminal_exec_line
 *         ├─ 切分 name / args
 *         ├─ cmd_find(name) → cmd_run(cmd, args, &ctx)
 *         └─ 持续命令 → 占一个 job 槽，返回 job id
 *
 * exit 特殊码：cmd_builtin.c 的 builtin_exit_start 返回 -999
 *             (= TERMINAL_EXIT_RC)，terminal_exec_line 识别到它就 terminal_stop
 *             且不打印 error 提示。
 */

#include "terminal.h"
#include "cmd_builtin.h"
#include "string_stream.h"

#include "ros.h"
#include "strings.h"

#include <string.h>

/* terminal.c 与 cmd_builtin.c 共享的 exit 特殊返回码 */
#define TERMINAL_EXIT_RC   (-999)

/* 无空闲 job 槽 */
#define TERMINAL_ERR_LIMIT (-3)

/* 最近一次初始化的终端（内置命令通过 terminal_current() 访问） */
static terminal_t *s_current;

/* 命令行里认为是"空白"的字符：空格 / 水平制表 / 回车 / 换行 */
static bool is_blank(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

/* 输出提示符（若还在行首、无活跃 job） */
static void term_show_prompt(terminal_t *term)
{
    if (term == NULL || term->out == NULL) {
        return;
    }
    if (term->prompt_shown || term->line_len > 0U || terminal_job_count(term) > 0) {
        return;
    }
    if (term->prompt[0] != '\0') {
        (void)stream_puts(term->out, term->prompt);
    }
    term->prompt_shown = true;
}

/* ============================== 异步任务池 ============================== */

/* 查找第一个空槽，返回槽下标；无则 -1 */
static int term_job_alloc(terminal_t *term)
{
    uint32_t i;

    if (term == NULL) {
        return -1;
    }
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        if (!term->jobs[i].used) {
            return (int)i;
        }
    }
    return -1;
}

/* 取指定 id 的 job；id 从 1 开始（= 槽下标 + 1） */
static term_job_t *term_job_get(terminal_t *term, int id)
{
    if (term == NULL || id <= 0 || id > (int)TERMINAL_JOB_MAX) {
        return NULL;
    }
    if (!term->jobs[id - 1].used) {
        return NULL;
    }
    return &term->jobs[id - 1];
}

int terminal_job_count(const terminal_t *term)
{
    uint32_t i;
    int n = 0;

    if (term == NULL) {
        return 0;
    }
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        if (term->jobs[i].used) {
            n++;
        }
    }
    return n;
}

int terminal_job_id_at(const terminal_t *term, uint32_t index)
{
    uint32_t i;
    uint32_t seen = 0U;

    if (term == NULL) {
        return 0;
    }
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        if (!term->jobs[i].used) {
            continue;
        }
        if (seen == index) {
            return (int)(i + 1U);
        }
        seen++;
    }
    return 0;
}

int terminal_job_pause(terminal_t *term, int id)
{
    term_job_t *job = term_job_get(term, id);

    if (job == NULL) {
        return -1;
    }
    return cmd_pause(job->cmd, &job->ctx);
}

int terminal_job_resume(terminal_t *term, int id)
{
    term_job_t *job = term_job_get(term, id);

    if (job == NULL) {
        return -1;
    }
    return cmd_resume(job->cmd, &job->ctx);
}

int terminal_job_stop(terminal_t *term, int id)
{
    term_job_t *job = term_job_get(term, id);

    if (job == NULL) {
        return -1;
    }
    cmd_stop(job->cmd, &job->ctx);
    job->used = false;
    job->cmd = NULL;
    term->prompt_shown = false;
    return 0;
}

void terminal_jobs_dump(terminal_t *term, stream_t *out)
{
    uint32_t i;

    if (out == NULL) {
        out = (term != NULL) ? term->out : NULL;
    }
    if (out == NULL) {
        return;
    }
    (void)stream_puts(out, "ID  CMD          STATE      REMAIN\n");
    (void)stream_puts(out, "--  -----------  ---------  ------\n");
    if (term == NULL) {
        return;
    }
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        const term_job_t *job = &term->jobs[i];

        if (!job->used || job->cmd == NULL) {
            continue;
        }
        (void)stream_printf(out, "%2u  %-11s  %-9s  %6u\n",
                            (unsigned)(i + 1U),
                            job->cmd->name != NULL ? job->cmd->name : "?",
                            cmd_state_name(job->ctx.state),
                            (unsigned)job->ctx.remain);
    }
}

terminal_t *terminal_current(void)
{
    return s_current;
}

/* ============================== 生命周期 ============================== */

/* 内置命令只注册一次 */
static bool s_builtin_registered;

int terminal_init(terminal_t *term, stream_t *in, stream_t *out,
                  const char *prompt)
{
    if (term == NULL || in == NULL || out == NULL) {
        return -1;
    }
    memset(term, 0, sizeof(*term));
    term->in = in;
    term->out = out;
    str_copy(term->prompt, sizeof(term->prompt),
             (prompt != NULL) ? prompt : "> ");
#ifdef FS_ENABLE
    str_copy(term->cwd, sizeof(term->cwd), "/");
#endif
    term->running = true;
    term->prompt_shown = false;

    if (!s_builtin_registered) {
        if (cmd_table_init() != 0) return -1;
        if (cmd_builtin_register() != 0) return -1;
        s_builtin_registered = true;
    }

    s_current = term;
    return 0;
}

void terminal_deinit(terminal_t *term)
{
    uint32_t i;

    if (term == NULL) {
        return;
    }
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        if (term->jobs[i].used) {
            cmd_stop(term->jobs[i].cmd, &term->jobs[i].ctx);
            term->jobs[i].used = false;
            term->jobs[i].cmd  = NULL;
        }
    }
    term->running = false;
    if (s_current == term) {
        s_current = NULL;
    }
}

/* ============================== 执行 ============================== */

/*
 * 启动一个持续命令：占 job 槽，返回 job id（> 0）；槽满返回 TERMINAL_ERR_LIMIT。
 */
static int term_start_job(terminal_t *term, const cmd_t *cmd, const cmd_ctx_t *ctx)
{
    int slot = term_job_alloc(term);

    if (slot < 0) {
        stream_printf(term->out, "no free job slot (max %u)\n",
                      (unsigned)TERMINAL_JOB_MAX);
        return TERMINAL_ERR_LIMIT;
    }
    term->jobs[slot].cmd  = cmd;
    term->jobs[slot].ctx  = *ctx;
    term->jobs[slot].used = true;
    term->prompt_shown = false;
    return slot + 1;
}

/*
 * terminal_exec_line - 执行一行命令
 *
 * 返回值：
 *   > 0  持续命令已启动，返回 job id
 *     0  一次性命令正常完成 / 空行
 *  <  0  错误（-1 未知命令，-3 任务槽满，其它为命令返回码）
 */
int terminal_exec_line(terminal_t *term, char *line)
{
    const cmd_t *cmd;
    cmd_ctx_t ctx;
    stream_t *saved;
    char *p;
    char *name;
    char *args;
    int rc;

    if (term == NULL || line == NULL || term->out == NULL) {
        return -1;
    }

    /* 前导空白过滤 → 空行直接忽略 */
    p = line;
    while (is_blank(*p)) {
        p++;
    }
    if (*p == '\0') {
        return 0;
    }

    /* 第一个单词 = 命令名，其后 = 参数文本（就地截断） */
    name = p;
    while (*p != '\0' && !is_blank(*p)) {
        p++;
    }
    if (*p != '\0') {
        *p++ = '\0';
        while (is_blank(*p)) {
            p++;
        }
    }
    args = p;

    cmd = cmd_find(name);
    if (cmd == NULL) {
        stream_printf(term->out, "unknown command: %s\n", name);
        return -1;
    }

    /* 命令里的 ros_printf / ros_scanf 走本终端输出流 */
    saved = ros_stdio();
    (void)ros_stdio_set(term->out);

    memset(&ctx, 0, sizeof(ctx));
#ifdef FS_ENABLE
    rc = cmd_run_to(cmd, args, &ctx, term->out, NULL,
                    term->cwd, (uint32_t)sizeof(term->cwd));
#else
    rc = cmd_run_to(cmd, args, &ctx, term->out, NULL, NULL, 0U);
#endif

    if (rc == TERMINAL_EXIT_RC) {
        terminal_stop(term);
        (void)ros_stdio_set(saved);
        return 0;
    }

    if (rc != 0) {
        stream_printf(term->out, "error=%d\n", rc);
        (void)ros_stdio_set(saved);
        return rc;
    }

    /* 持续命令：需要跨 tick 驱动 */
    if (ctx.state == CMD_STATE_RUNNING &&
        (cmd->on_tick != NULL || ctx.deadline != 0U)) {
        rc = term_start_job(term, cmd, &ctx);
        if (rc > 0) {
            stream_printf(term->out, "[job %d %s started]\n", rc, name);
        } else {
            /* 无空闲槽：命令已启动但无法跟踪，立即停止清理 */
            cmd_stop(cmd, &ctx);
        }
        (void)ros_stdio_set(saved);
        return rc;
    }

    (void)ros_stdio_set(saved);
    return 0;
}

/* ============================== tick / step ============================== */

/* 驱动全部 job 一帧；返回本帧结束的 job 个数 */
static int term_tick_jobs(terminal_t *term)
{
    uint32_t i;
    int finished = 0;
    stream_t *saved = ros_stdio();

    (void)ros_stdio_set(term->out);
    for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
        term_job_t *job = &term->jobs[i];

        if (!job->used || job->cmd == NULL) {
            continue;
        }
        if (cmd_tick(job->cmd, &job->ctx)) {
            /* 自然结束：调 on_stop 清理，释放槽位 */
            cmd_stop(job->cmd, &job->ctx);
            stream_printf(term->out, "[job %u %s done]\n",
                          (unsigned)(i + 1U),
                          job->cmd->name != NULL ? job->cmd->name : "?");
            job->used = false;
            job->cmd  = NULL;
            finished++;
        }
    }
    (void)ros_stdio_set(saved);
    return finished;
}

/* 单次 tick 最多消化的输入字节数（防止一个 tick 里无限循环） */
#define TERMINAL_TICK_READ_MAX   512U

/* 单次读取的块大小：减少逐字节 stream_read / HAL 调用 */
#define TERMINAL_READ_CHUNK      64U

/* 处理一个输入字节；返回 false 表示终端已停止（exit），应结束本帧 */
static bool term_feed_byte(terminal_t *term, unsigned char ch)
{
    term->prompt_shown = false;
    if (ch == '\n' || ch == '\r') {
        term->line[term->line_len] = '\0';
        (void)terminal_exec_line(term, term->line);
        term->line_len = 0U;
        return term->running;
    }
    if (ch == '\b' || ch == 0x7FU) {
        /* 退格：回删已输入的最后一个字符（回显由输入层负责） */
        if (term->line_len > 0U) {
            term->line_len--;
        }
    } else if (term->line_len + 1U < sizeof(term->line)) {
        term->line[term->line_len++] = (char)ch;
    }
    return true;
}

/*
 * terminal_tick - 协作式一帧
 *
 * 1) 驱动全部异步 job（cmd_tick，结束时 cmd_stop + 释放槽位）
 * 2) 把输入流里当前可用的字节尽量读完，按 '\n' 切成行逐行执行
 *    —— 一次粘包多行脚本也会在本次 tick 内按行依次执行；
 *    行尾不足一行时留在 term->line 等下一帧。
 * 3) 空闲时输出 prompt
 *
 * 返回 false 表示终端已停止（exit / terminal_stop）或输入已关闭（EOF），
 * 调用方可以退出循环。
 */
bool terminal_tick(terminal_t *term)
{
    uint32_t budget = TERMINAL_TICK_READ_MAX;
    bool eof = false;

    if (term == NULL || term->in == NULL || term->out == NULL ||
        !term->running) {
        return false;
    }

    /* 1) 驱动全部异步 job */
    (void)term_tick_jobs(term);

    /* 2) 尽量读完当前可用数据 → 逐行执行（支持一次输入多行脚本）。
     *    一次读一块而不是逐字节读，避免每个字节都进一次 stream/HAL 调用。 */
    while (budget > 0U) {
        unsigned char chunk[TERMINAL_READ_CHUNK];
        uint32_t want = (budget < sizeof(chunk)) ? budget
                                                 : (uint32_t)sizeof(chunk);
        int r = stream_read(term->in, chunk, want, 0U);
        int i;

        if (r == 0) {
            break;                     /* 暂无数据 */
        }
        if (r < 0) {
            eof = true;                /* 输入关闭 */
            break;
        }
        budget -= (uint32_t)r;
        for (i = 0; i < r; i++) {
            if (!term_feed_byte(term, chunk[i])) {
                break;                 /* exit：停止后续字节 */
            }
        }
        if (!term->running) {
            break;
        }
    }

    if (!term->running || eof) {
        return false;                  /* 已停止 / 输入关闭：调用方可退出 */
    }

    /* 3) 空闲时输出 prompt */
    term_show_prompt(term);

    return true;
}

/*
 * terminal_exec_script - 执行一段多行脚本
 *
 * 用 string_stream 包装 script，按行读取后交给 terminal_exec_line。
 * 空行忽略；某行 exit 会终止后续行执行。
 *
 * 返回最后一个负的返回码（命令错误），全部成功返回 0。
 */
int terminal_exec_script(terminal_t *term, const char *script)
{
    string_stream_t ss;
    stream_t *in;
    char line[TERMINAL_LINE_MAX];
    int rc = 0;

    if (term == NULL || script == NULL) {
        return -1;
    }
    if (string_stream_open_read(&ss, script, (uint32_t)strlen(script)) != 0) {
        return -1;
    }
    in = (stream_t *)&ss;

    for (;;) {
        int n = stream_gets(in, line, sizeof(line));
        int r;

        if (n < 0) {
            break;                     /* 脚本读完 */
        }
        r = terminal_exec_line(term, line);
        if (r < 0) {
            rc = r;
        }
        if (!term->running) {
            break;                     /* exit 终止脚本 */
        }
    }

    string_stream_close(&ss);
    return rc;
}

void terminal_stop(terminal_t *term)
{
    if (term != NULL) {
        term->running = false;
    }
}

