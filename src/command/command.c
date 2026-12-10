/*
 * command.c - 命令表注册 + cmd_t 状态机
 *
 * 分层：
 *   s_cmd_table (map)     → 全局命令注册表，key=命令名 value=cmd_t*
 *   cmd_register / unregister / find → 命令表操作
 *   cmd_run / pause / resume / stop / tick → 状态机驱动
 *
 * 状态机：
 *   IDLE ──on_start 成功──► RUNNING ──on_tick>0 或 deadline 到期──► FINISHED
 *                            │
 *                            └──cmd_pause──► PAUSED ──cmd_resume──► RUNNING
 *   cmd_stop 立即跳到 FINISHED（调 on_stop 回调）
 *
 * 并发安全：cmd_ctx_t 每命令一份，互不干扰；s_cmd_table 假定初始化后不再写
 *           （注册在启动阶段一次性完成），所以读无锁。
 */

#include "command.h"

#include "ros.h"
#include "libc/libc.h"
#include "libc/libc.h"

#include <limits.h>
#include <string.h>

/* ============================== 全局命令表 ============================== */

/* 全局命令注册表（s_cmd_table 是 extern 声明，这里定义） */
map_t s_cmd_table;

/* 惰性初始化标记：cmd_register 会在第一次被调时自动 cmd_table_init */
static bool s_table_ready;

/*
 * cmd_table_init - 初始化全局命令表
 *
 * 用 map_init 创建空 map。幂等（s_table_ready=true 时直接返回 0）。
 * 正常情况下只在 terminal_init / app 层启动时调一次。
 *
 * 返回 0 成功，-1 map_init 失败。
 */
int cmd_table_init(void)
{
    if (s_table_ready) return 0;
    if (map_init(&s_cmd_table) != 0) return -1;
    s_table_ready = true;
    return 0;
}

/*
 * cmd_register - 注册一条命令
 *
 * @cmd 指向静态 / 全局 cmd_t 实例（只存指针，不复制，必须保证存活）。
 *      要求 cmd->name != NULL 且 cmd->on_start != NULL。
 *
 * 行为：
 *   - 若命令表未初始化则先 cmd_table_init；
 *   - 同名命令已存在时，先 map_remove 再 map_put（覆盖）。
 *
 * 返回 0 成功，-1 参数非法或 map_put 失败。
 */
int cmd_register(const cmd_t *cmd)
{
    if (!s_table_ready) {
        if (cmd_table_init() != 0) return -1;
    }
    if (cmd == NULL || cmd->name == NULL || cmd->name[0] == '\0' ||
        cmd->on_start == NULL) {
        return -1;
    }
    /* 同名覆盖：先删再插，保证新指针替换旧指针 */
    if (map_contains(&s_cmd_table, cmd->name)) {
        map_remove(&s_cmd_table, cmd->name);
    }
    return map_put(&s_cmd_table, cmd->name, (void *)cmd) ? 0 : -1;
}

/*
 * cmd_unregister - 注销一条命令
 *
 * @name 命令名字串。
 *
 * 返回 0 成功，-1 命令名不存在 / 命令表未初始化。
 */
int cmd_unregister(const char *name)
{
    if (!s_table_ready) return -1;
    if (name == NULL) return -1;
    return map_remove(&s_cmd_table, name) ? 0 : -1;
}

/*
 * cmd_find - 查找命令
 *
 * @name 命令名字串（区分大小写）。
 *
 * 返回命令指针；未找到 / NULL 入参 / 表未初始化均返回 NULL。
 */
const cmd_t *cmd_find(const char *name)
{
    void *v;
    if (!s_table_ready || name == NULL) return NULL;
    if (!map_get(&s_cmd_table, name, &v)) return NULL;
    return (const cmd_t *)v;
}

/* ============================== ctx 辅助 ============================== */

/*
 * cmd_ctx_init - 清零 ctx 并设为 IDLE
 *
 * cmd_run 内部自动调；外部一般不直接用。
 */
void cmd_ctx_init(cmd_ctx_t *ctx)
{
    if (ctx == NULL) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->state  = CMD_STATE_IDLE;
}

/*
 * cmd_ctx_reset - 同 cmd_ctx_init（别名，语义一样）
 *
 * 语义上 init 用于首次创建，reset 用于命令结束后复用到下一次。
 */
void cmd_ctx_reset(cmd_ctx_t *ctx)
{
    if (ctx == NULL) return;
    memset(ctx, 0, sizeof(*ctx));
    ctx->state = CMD_STATE_IDLE;
}

/* ============================== 状态机驱动 ============================== */

/* cmd_state_t → 可读状态名，调试日志用 */
const char *cmd_state_name(cmd_state_t s)
{
    switch (s) {
    case CMD_STATE_IDLE:     return "idle";
    case CMD_STATE_RUNNING:  return "running";
    case CMD_STATE_PAUSED:   return "paused";
    case CMD_STATE_FINISHED: return "finished";
    default:                 return "?";
    }
}

/*
 * cmd_run - 启动一条命令
 *
 * @cmd  命令描述（来自 cmd_find）
 * @args 命令名之后的完整参数字符串（可能为空串 ""）
 * @ctx  命令上下文，由调用方提供（通常是栈上 cmd_ctx_t）
 *
 * 流程：
 *   1. cmd_ctx_init(ctx) 清零 + 置 IDLE
 *   2. ctx->out = ros_stdio()（终端调用前已把 ros_stdio 切到 term->out）
 *   3. cmd->on_start(ctx, args)
 *      - 返回 0  → ctx.state = RUNNING，返回 0
 *      - 返回非 0 → ctx.state = FINISHED, ctx.result=rc, ctx.finished=true，返回 rc
 *
 * 一次性命令：on_start 里直接执行完，ctx.deadline 不设；
 *             cmd_tick 会因 deadline==0 而不主动 finished，但调用方可以直接 cmd_stop。
 * 持续命令：on_start 里设 ctx.deadline = ros_tick_get() + ms；
 *           terminal 主循环每 tick 调 cmd_tick(ctx)。
 */
int cmd_run(const cmd_t *cmd, const char *args, cmd_ctx_t *ctx)
{
    return cmd_run_to(cmd, args, ctx, NULL, NULL, NULL, 0U);
}

int cmd_run_to(const cmd_t *cmd, const char *args, cmd_ctx_t *ctx,
               stream_t *out, void *user, char *cwd, uint32_t cwd_cap)
{
    int rc;

    if (cmd == NULL || ctx == NULL) return -1;
    cmd_ctx_init(ctx);
    ctx->out = (out != NULL) ? out : ros_stdio();   /* 命令应写 ctx->out */
    ctx->user = user;
#ifdef FS_ENABLE
    if (cwd != NULL && cwd_cap > 0U && cwd[0] != '\0') {
        (void)libc_copy(ctx->cwd, sizeof(ctx->cwd), cwd);
    } else {
        (void)libc_copy(ctx->cwd, sizeof(ctx->cwd), "/");
    }
#else
    (void)cwd;
    (void)cwd_cap;
#endif
    rc = cmd->on_start(ctx, args);
#ifdef FS_ENABLE
    /* cd 等命令可能修改 ctx->cwd，回写到会话层的持久缓冲 */
    if (cwd != NULL && cwd_cap > 0U) {
        (void)libc_copy(cwd, cwd_cap, ctx->cwd);
    }
#endif
    if (rc == 0) {
        ctx->state = CMD_STATE_RUNNING;
    } else {
        /* on_start 失败：命令直接结束，不进 RUNNING */
        ctx->state   = CMD_STATE_FINISHED;
        ctx->result  = rc;
        ctx->finished = true;
    }
    return rc;
}

/*
 * cmd_pause - 暂停命令
 *
 * 前置状态：ctx->state == RUNNING
 * 后置状态：ctx->state = PAUSED, ctx->paused = true
 *
 * 行为：
 *   1. 算 remain = max(deadline - now, 0)，保存在 ctx->remain
 *   2. 若 cmd->on_pause != NULL，调它让命令自己处理
 *      - on_pause 返回非 0 → 命令声明不支持暂停，回滚 remain，返回 -1
 *   3. 默认：ctx->paused = true, state = PAUSED
 *
 * 命令可以自定义 on_pause 做额外操作（如关定时器、关 DMA），
 * 但 remain 的计算已经在框架里完成了。
 */
int cmd_pause(const cmd_t *cmd, cmd_ctx_t *ctx)
{
    uint32_t now;

    if (ctx == NULL) return -1;
    /* 只有 RUNNING 的命令能 pause；已 PAUSED / FINISHED 视为幂等返回 0 */
    if (ctx->state != CMD_STATE_RUNNING) return 0;

    /* 算剩余时间（无 deadline 则 remain=0） */
    now = ros_tick_get();
    if (ctx->deadline > now) {
        ctx->remain = ctx->deadline - now;
    } else {
        ctx->remain = 0U;
    }

    /* 命令自定义 pause 逻辑（可选） */
    if (cmd != NULL && cmd->on_pause != NULL) {
        if (cmd->on_pause(ctx) != 0) {
            /* 回调说"我不支持 pause" → 回滚 remain，保持 RUNNING */
            ctx->remain = 0U;
            return -1;
        }
    }
    ctx->paused = true;
    ctx->state  = CMD_STATE_PAUSED;
    return 0;
}

/*
 * cmd_resume - 恢复命令
 *
 * 前置状态：ctx->state == PAUSED
 * 后置状态：ctx->state = RUNNING, ctx->paused = false
 *
 * 行为：
 *   1. 若 cmd->on_resume != NULL，先调它
 *   2. 默认：ctx->deadline = ros_tick_get() + ctx->remain（重新起点）
 *
 * 命令可以自定义 on_resume（如重启定时器、DMA），
 * 但重新算 deadline 是框架默认行为。
 */
int cmd_resume(const cmd_t *cmd, cmd_ctx_t *ctx)
{
    if (ctx == NULL) return -1;
    /* 只有 PAUSED 的命令能 resume；其它状态视为幂等 */
    if (ctx->state != CMD_STATE_PAUSED) return 0;

    if (cmd != NULL && cmd->on_resume != NULL) {
        if (cmd->on_resume(ctx) != 0) return -1;
    }
    /* 默认：从现在起剩余 remain 毫秒 */
    ctx->deadline = ros_tick_get() + ctx->remain;
    ctx->paused   = false;
    ctx->state    = CMD_STATE_RUNNING;
    return 0;
}

/*
 * cmd_stop - 强制停止命令
 *
 * 前置：任意状态都可以调
 * 行为：
 *   - 若 cmd->on_stop != NULL，先调它让命令清理动态资源
 *   - 然后 state=FINISHED, paused=false, finished=true
 *
 * 调用方一般是 terminal 层（收到 ^C / 用户命令）或命令自己的 on_tick。
 */
void cmd_stop(const cmd_t *cmd, cmd_ctx_t *ctx)
{
    if (ctx == NULL) return;
    if (cmd != NULL && cmd->on_stop != NULL) {
        cmd->on_stop(ctx);
    }
    ctx->state   = CMD_STATE_FINISHED;
    ctx->paused  = false;
    ctx->finished = true;
}

/*
 * cmd_tick - tick 驱动（持续命令每 tick 必调）
 *
 * 返回 true 表示本 tick 命令已自然结束（ctx->finished=true）；
 * 返回 false 表示继续跑。
 *
 * 推进逻辑（分两层）：
 *   1. 有 cmd->on_tick 回调 → 优先让它驱动：
 *      - 返回 >0 → 命令主动宣告完成 → finished=true
 *      - 返回 <0 → 命令异常 → ctx.result=rc, finished=true
 *      - 返回  0 → 继续跑，仍要进入第 2 步查 deadline
 *   2. deadline 自动推进：
 *      - ctx->deadline != 0U && now >= deadline → finished=true
 *      - deadline == 0 的命令（无定时器）不会自动 finished
 *
 * 状态过滤：只有 RUNNING && !paused 的 ctx 才会进入 tick 逻辑；
 *           其它状态（IDLE/PAUSED/FINISHED）一律返回 false。
 *
 * 典型调用点：terminal 主循环里每 1ms tick 驱动一次。
 */
bool cmd_tick(const cmd_t *cmd, cmd_ctx_t *ctx)
{
    uint32_t now;
    int rc;

    /* 状态闸门：只有 RUNNING 且未暂停才处理 */
    if (ctx == NULL || ctx->state != CMD_STATE_RUNNING || ctx->paused) {
        return false;
    }

    /* 第一层：on_tick 回调驱动 */
    if (cmd != NULL && cmd->on_tick != NULL) {
        rc = cmd->on_tick(ctx);
        if (rc > 0) {
            /* 命令主动宣告完成 */
            ctx->finished = true;
            ctx->state = CMD_STATE_FINISHED;
            return true;
        }
        if (rc < 0) {
            /* 命令异常结束 */
            ctx->result   = rc;
            ctx->finished = true;
            ctx->state    = CMD_STATE_FINISHED;
            return true;
        }
        /* rc == 0：继续跑，落到第二层检查 deadline */
    }

    /* 第二层：deadline 到期自动推进 */
    now = ros_tick_get();
    if (ctx->deadline != 0U && now >= ctx->deadline) {
        ctx->finished = true;
        ctx->state    = CMD_STATE_FINISHED;
        return true;
    }
    return false;
}

/* ============================== 调试 ============================== */

/*
 * cmd_ctx_debug - 把 ctx 状态打成可读串（调试日志）
 *
 * 例如："sleep state=running remain=150 [paused] [done] res=0"
 *
 * @cmd 可以 NULL；@ctx 可以 NULL（输出 "(null ctx)"）
 */
void cmd_ctx_debug(const cmd_t *cmd, const cmd_ctx_t *ctx, char *buf, uint32_t cap)
{
    if (buf == NULL || cap == 0U) return;
    if (ctx == NULL) {
        (void)libc_copy(buf, cap, "(null ctx)");
        return;
    }
    if (cmd == NULL) {
        (void)snprintf(buf, cap, "state=%s remain=%u%s res=%d",
                         cmd_state_name(ctx->state), (unsigned)ctx->remain,
                         ctx->paused ? " [paused]" : "", ctx->result);
        return;
    }
    (void)snprintf(buf, cap, "%s state=%s remain=%u%s%s res=%d",
                     cmd->name, cmd_state_name(ctx->state),
                     (unsigned)ctx->remain,
                     ctx->paused ? " [paused]" : "",
                     ctx->finished ? " [done]" : "",
                     ctx->result);
}

/* ============================== 参数辅助 ============================== */

static bool cmd_is_space(char c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

/*
 * cmd_args_split - 空白切分 + 双引号成组
 *
 * @args 命令名之后的原始参数字符串（可为 NULL）
 * @buf  工作缓冲（args 会被拷入后就地切分）
 * @cap  buf 字节数
 * @argv 输出 token 指针数组
 * @max  最多 token 数
 *
 * 返回 token 数。超长输入按 cap 截断。
 */
int cmd_args_split(const char *args, char *buf, uint32_t cap,
                   char **argv, int max)
{
    uint32_t n = 0U;
    int argc = 0;
    char *p;

    if (args == NULL || buf == NULL || cap == 0U || argv == NULL || max <= 0) {
        return 0;
    }
    while (args[n] != '\0' && n + 1U < cap) {
        buf[n] = args[n];
        n++;
    }
    buf[n] = '\0';

    p = buf;
    while (*p != '\0') {
        while (cmd_is_space(*p)) {
            *p++ = '\0';
        }
        if (*p == '\0' || argc >= max) {
            break;
        }
        if (*p == '"') {
            p++;                            /* 跳过前引号 */
            argv[argc++] = p;
            while (*p != '\0' && *p != '"') {
                if (*p == '\\' && p[1] != '\0') {
                    p++;                    /* 保留转义：跳过被转义的字符 */
                }
                p++;
            }
            if (*p == '"') {
                *p++ = '\0';
            }
        } else {
            argv[argc++] = p;
            while (*p != '\0' && !cmd_is_space(*p)) {
                p++;
            }
            if (*p != '\0') {
                *p++ = '\0';
            }
        }
    }
    return argc;
}

bool cmd_arg_int(const char *s, int *out)
{
    char *end = NULL;
    long v;

    if (s == NULL || out == NULL) {
        return false;
    }
    v = strtol(s, &end, 10);
    if (end == s || *end != '\0' || v < INT_MIN || v > INT_MAX) {
        return false;
    }
    *out = (int)v;
    return true;
}

bool cmd_arg_uint(const char *s, uint32_t *out)
{
    char *end = NULL;
    unsigned long v;

    if (s == NULL || out == NULL) {
        return false;
    }
    v = strtoul(s, &end, 10);
    if (end == s || *end != '\0' || s[0] == '-' || v > UINT32_MAX) {
        return false;
    }
    *out = (uint32_t)v;
    return true;
}

bool cmd_arg_float(const char *s, float *out)
{
    char *end = NULL;
    float v;

    if (s == NULL || out == NULL) {
        return false;
    }
    v = strtof(s, &end);
    if (end == s || *end != '\0') {
        return false;
    }
    *out = v;
    return true;
}
