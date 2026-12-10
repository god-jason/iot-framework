/*
 * terminal_test.c - 极简行式终端单元测试
 *
 * 用内存流喂入文本行、捕获输出，验证：
 *   - 空行忽略、命令名与参数切分；
 *   - 参数由命令自行解析（示例用 string_stream + stream_scanf 按格式解析参数）；
 *   - 命令里用 ros_scanf 交互输入；
 *   - 流式逐行执行、内建 help/exit/quit；
 *   - cmd_t 命令表的同名覆盖 / 注销。
 */

#include "test.h"
#include "common.h"
#include "terminal.h"
#include "command.h"
#include "string_stream.h"
#include "ros.h"

#include <string.h>

/* ---------------- 测试用流：读输入串、写输出缓冲 ---------------- */

typedef struct {
    const char *in;
    uint32_t    in_len;
    uint32_t    in_pos;
    char        out[1024];
    uint32_t    out_len;
} mem_io_t;

static int mem_read(stream_t *s, void *buf, uint32_t len,
                    uint32_t timeout_ms)
{
    mem_io_t *m = (mem_io_t *)s->user;

    (void)timeout_ms;
    if (m == NULL || buf == NULL || len == 0U) return -1;
    if (m->in_pos >= m->in_len) return -1;   /* EOF */
    *(uint8_t *)buf = (uint8_t)m->in[m->in_pos++];
    return 1;
}

static int mem_write(stream_t *s, const void *buf, uint32_t len)
{
    mem_io_t *m = (mem_io_t *)s->user;
    uint32_t i;

    if (m == NULL || buf == NULL) return -1;
    for (i = 0U; i < len; i++) {
        if (m->out_len + 1U >= sizeof(m->out)) break;
        m->out[m->out_len++] = ((const char *)buf)[i];
    }
    m->out[m->out_len] = '\0';
    return (int)len;
}

static void mem_init(mem_io_t *m, stream_t *io, const char *text)
{
    memset(m, 0, sizeof(*m));
    m->in = text;
    m->in_len = (text != NULL) ? (uint32_t)strlen(text) : 0U;

    memset(io, 0, sizeof(*io));
    io->read = mem_read;
    io->write = mem_write;
    io->close = NULL;
    io->user = m;
}

static void mem_set_input(mem_io_t *m, const char *text)
{
    m->in = text;
    m->in_len = (text != NULL) ? (uint32_t)strlen(text) : 0U;
    m->in_pos = 0U;
}

static void mem_clear_output(mem_io_t *m)
{
    m->out_len = 0U;
    m->out[0] = '\0';
}

/* ---------------- 测试命令（走 cmd_t 接口） ---------------- */

static int echo_start(cmd_ctx_t *ctx, const char *args)
{
    cmd_printf(ctx, "%s\n", args);
    return 0;
}

static int add_start(cmd_ctx_t *ctx, const char *args)
{
    string_stream_t ss;
    int a = 0, b = 0;

    if (string_stream_open_read(&ss, args, (uint32_t)strlen(args)) != 0) return -1;
    if (stream_scanf((stream_t *)&ss, "%d %d", &a, &b) != 2) {
        string_stream_close(&ss);
        return -2;
    }
    string_stream_close(&ss);
    cmd_printf(ctx, "%d\n", a + b);
    return 0;
}

static int fail_start(cmd_ctx_t *ctx, const char *args)
{
    (void)ctx;
    return (args != NULL && args[0] != '\0') ? (args[0] - '0') : -9;
}

static int ask_start(cmd_ctx_t *ctx, const char *args)
{
    int v = 0;

    (void)args;
    if (scanf("%d", &v) != 1) return -1;
    cmd_printf(ctx, "got=%d\n", v);
    return 0;
}

/* 持续命令：设一个很远的 deadline，用于测试异步任务/暂停恢复 */
static int hold_start(cmd_ctx_t *ctx, const char *args)
{
    (void)args;
    ctx->deadline = ros_tick_get() + 60000U;
    cmd_printf(ctx, "hold\n");
    return 0;
}

/* 持续命令：on_tick 立即返回 1 → 下一个 tick 就结束 */
static int quick_tickfn(cmd_ctx_t *ctx)
{
    (void)ctx;
    return 1;
}

static int quick_start(cmd_ctx_t *ctx, const char *args)
{
    (void)args; (void)ctx;
    return 0;
}

static const cmd_t cmds[] = {
    { "echo", "print arguments",        echo_start,  NULL, NULL, NULL, NULL },
    { "add",  "add two integers",       add_start,   NULL, NULL, NULL, NULL },
    { "fail", "return given error code", fail_start,  NULL, NULL, NULL, NULL },
    { "ask",  "read int via ros_scanf", ask_start,   NULL, NULL, NULL, NULL },
    { "hold", "long-running job",       hold_start,  NULL, NULL, NULL, NULL },
    { "quick","job that ends next tick",quick_start, quick_tickfn, NULL, NULL, NULL },
};
static uint32_t s_cmds_registered;

static void register_cmds(void)
{
    uint32_t i;
    if (s_cmds_registered) return;
    for (i = 0U; i < (uint32_t)(sizeof(cmds) / sizeof(cmds[0])); i++) {
        TF_CHECK_INT(cmd_register(&cmds[i]), 0);
    }
    s_cmds_registered = true;
}

/* exec_line 会就地改写命令行（切分命令名/参数），字面量不可写，
 * 测试统一用可写副本调用。 */
static int exec_text(terminal_t *term, const char *text)
{
    char buf[TERMINAL_LINE_MAX];

    libc_copy(buf, sizeof(buf), text);
    return terminal_exec_line(term, buf);
}

/* ---------------- 测试入口 ---------------- */

void ut_terminal(void)
{
    mem_io_t   m;
    mem_io_t   m2;
    stream_t   io;
    stream_t   io2;
    terminal_t t;
    char       line[64];

    /* ---------------- 行执行：空行 / 参数切分 / 未知命令 ---------------- */
    tf_begin("terminal/行执行");

    mem_init(&m, &io, "");
    TF_CHECK_INT(terminal_init(&t, &io, &io, ""), 0);
    register_cmds();

    TF_CHECK_INT(terminal_exec_line(&t, ""), 0);          /* 空行 */
    TF_CHECK_INT(terminal_exec_line(&t, "   \t  "), 0);   /* 全空白 */

    libc_copy(line, sizeof(line), "  echo   hello   world  ");
    TF_CHECK_INT(terminal_exec_line(&t, line), 0);
    TF_CHECK(strstr(m.out, "hello   world") != NULL);

    mem_clear_output(&m);
    libc_copy(line, sizeof(line), "add 12 30");
    TF_CHECK_INT(terminal_exec_line(&t, line), 0);
    TF_CHECK(strstr(m.out, "42\n") != NULL);

    mem_clear_output(&m);
    libc_copy(line, sizeof(line), "add x y");
    TF_CHECK_INT(terminal_exec_line(&t, line), -2);
    TF_CHECK(strstr(m.out, "error=-2") != NULL);

    mem_clear_output(&m);
    libc_copy(line, sizeof(line), "nosuchcmd 1");
    TF_CHECK_INT(terminal_exec_line(&t, line), -1);
    TF_CHECK(strstr(m.out, "unknown command: nosuchcmd") != NULL);

    tf_end();

    /* ---------------- 流式逐行执行 ---------------- */
    tf_begin("terminal/流式执行");

    mem_set_input(&m, "echo one\n\nask\n77\nexit\necho never\n");
    mem_clear_output(&m);
    terminal_deinit(&t);
    TF_CHECK_INT(terminal_init(&t, &io, &io, ">"), 0);
    register_cmds();
    while (terminal_tick(&t)) {
        /* 内存流无阻塞：tick 到退出 / EOF 即可 */
    }

    TF_CHECK(strstr(m.out, "one\n") != NULL);
    TF_CHECK(strstr(m.out, "got=77\n") != NULL);
    TF_CHECK(strstr(m.out, "never") == NULL);
    TF_CHECK(!t.running);

    tf_end();

    /* ---------------- 异步任务：多 job / 暂停恢复 / 停止 ---------------- */
    tf_begin("terminal/异步任务");

    mem_init(&m, &io, "");
    TF_CHECK_INT(terminal_init(&t, &io, &io, ""), 0);
    register_cmds();

    /* 两个持续命令同时启动 → 分别占 job 1 / job 2 */
    TF_CHECK_INT(exec_text(&t, "hold"), 1);
    TF_CHECK_INT(exec_text(&t, "hold"), 2);
    TF_CHECK_INT(terminal_job_count(&t), 2);
    TF_CHECK_INT(terminal_job_id_at(&t, 0U), 1);
    TF_CHECK_INT(terminal_job_id_at(&t, 1U), 2);

    /* 暂停 / 恢复 job 1 */
    mem_clear_output(&m);
    TF_CHECK_INT(exec_text(&t, "pause 1"), 0);
    TF_CHECK(strstr(m.out, "job 1 paused") != NULL);
    TF_CHECK_INT(exec_text(&t, "resume 1"), 0);
    TF_CHECK(strstr(m.out, "job 1 resumed") != NULL);

    /* jobs 列表能看到两条 */
    mem_clear_output(&m);
    TF_CHECK_INT(exec_text(&t, "jobs"), 0);
    TF_CHECK(strstr(m.out, "hold") != NULL);

    /* 停止 job 2 */
    TF_CHECK_INT(exec_text(&t, "kill 2"), 0);
    TF_CHECK_INT(terminal_job_count(&t), 1);

    /* quick：下一个 tick 自动结束并释放槽位 */
    TF_CHECK_INT(exec_text(&t, "quick"), 2);
    mem_clear_output(&m);
    (void)terminal_tick(&t);
    TF_CHECK(strstr(m.out, "done") != NULL);
    TF_CHECK_INT(terminal_job_count(&t), 1);

    /* 清掉剩余 job */
    TF_CHECK_INT(terminal_job_stop(&t, 1), 0);
    TF_CHECK_INT(terminal_job_count(&t), 0);
    TF_CHECK_INT(terminal_job_stop(&t, 1), -1);   /* 已不存在 */

    /* 真实内置 sleep：异步 + 暂停 / 恢复（暂停后不再消耗时间） */
    TF_CHECK_INT(exec_text(&t, "sleep 5000"), 1);
    mem_clear_output(&m);
    TF_CHECK_INT(exec_text(&t, "pause 1"), 0);
    TF_CHECK(strstr(m.out, "job 1 paused") != NULL);
    mem_clear_output(&m);
    TF_CHECK_INT(exec_text(&t, "jobs"), 0);
    TF_CHECK(strstr(m.out, "paused") != NULL);
    TF_CHECK_INT(exec_text(&t, "resume 1"), 0);
    TF_CHECK_INT(exec_text(&t, "kill 1"), 0);
    TF_CHECK_INT(terminal_job_count(&t), 0);

    /* 槽位上限：同时启动超过 TERMINAL_JOB_MAX 个 */
    {
        uint32_t i;
        int last = 0;

        for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
            TF_CHECK_INT(exec_text(&t, "hold"), (int)(i + 1U));
        }
        last = exec_text(&t, "hold");
        TF_CHECK(last < 0);                         /* 槽满报错 */
        for (i = 0U; i < TERMINAL_JOB_MAX; i++) {
            TF_CHECK_INT(terminal_job_stop(&t, (int)(i + 1U)), 0);
        }
    }

    tf_end();

    /* ---------------- 多行脚本：一次性输入、内部按行执行 ---------------- */
    tf_begin("terminal/多行脚本");

    mem_init(&m, &io, "");
    TF_CHECK_INT(terminal_init(&t, &io, &io, ""), 0);
    register_cmds();

    /* 字符串脚本：逐行执行 */
    mem_clear_output(&m);
    TF_CHECK_INT(terminal_exec_script(&t, "echo a\necho b\nadd 1 2\n"), 0);
    TF_CHECK(strstr(m.out, "a\n") != NULL);
    TF_CHECK(strstr(m.out, "b\n") != NULL);
    TF_CHECK(strstr(m.out, "3\n") != NULL);

    /* 某行出错不中断后续行，返回最后一个错误码 */
    mem_clear_output(&m);
    TF_CHECK_INT(terminal_exec_script(&t, "nosuch\necho c\n"), -1);
    TF_CHECK(strstr(m.out, "c\n") != NULL);

    /* 流里一次到达多行：单个 tick 内全部按行执行 */
    mem_set_input(&m, "echo x\necho y\n");
    mem_clear_output(&m);
    (void)terminal_tick(&t);
    TF_CHECK(strstr(m.out, "x\n") != NULL);
    TF_CHECK(strstr(m.out, "y\n") != NULL);

    /* 半行留到下一帧：先 "echo z" 无换行不执行，补 '\n' 后执行 */
    mem_set_input(&m, "echo z");
    mem_clear_output(&m);
    (void)terminal_tick(&t);
    TF_CHECK(strstr(m.out, "z\n") == NULL);
    mem_set_input(&m, "\n");
    mem_clear_output(&m);
    (void)terminal_tick(&t);
    TF_CHECK(strstr(m.out, "z\n") != NULL);

    tf_end();

    /* ---------------- 输出流：命令写 ctx->out ---------------- */
    tf_begin("terminal/输出流");

    mem_init(&m, &io, "");
    mem_init(&m2, &io2, "");
    TF_CHECK_INT(terminal_init(&t, &io, &io, ""), 0);
    register_cmds();

    /* cmd_run 以当前 ros_stdio 作为 ctx->out；把 ros_stdio 指到 io2 后启动命令，
     * 命令输出应落到 io2 而不是终端流 io。 */
    {
        stream_t *saved = ros_stdio();
        cmd_ctx_t cctx;
        const cmd_t *c = cmd_find("echo");

        mem_clear_output(&m);
        mem_clear_output(&m2);
        (void)ros_stdio_set(&io2);
        TF_CHECK_INT(cmd_run(c, "via-ctx", &cctx), 0);
        (void)ros_stdio_set(saved);

        TF_CHECK(cctx.out == &io2);               /* 默认取 ros_stdio */
        TF_CHECK(strstr(m2.out, "via-ctx") != NULL);
        TF_CHECK(strstr(m.out, "via-ctx") == NULL);
    }

    tf_end();

    /* ---------------- 命令表：重名覆盖 / 注销 ---------------- */
    tf_begin("terminal/命令表");

    mem_init(&m, &io, "");
    TF_CHECK_INT(terminal_init(&t, &io, &io, ""), 0);

    /* 覆盖 help（内置 help 已注册） */
    {
        static const cmd_t override = { "help", "custom help", echo_start, NULL, NULL, NULL, NULL };
        const cmd_t *found;

        TF_CHECK_INT(cmd_register(&override), 0);  /* 同名覆盖 */
        found = cmd_find("help");
        TF_CHECK(found != NULL);
        TF_CHECK(strcmp(found->desc, "custom help") == 0);

        TF_CHECK_INT(cmd_unregister("help"), 0);
        TF_CHECK(cmd_find("help") == NULL);
        TF_CHECK_INT(cmd_unregister("nosuch"), -1);
    }

    tf_end();
}
