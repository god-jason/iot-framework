/*
 * cmd_builtin.c - terminal 内建命令集合
 *
 * 所有命令都走 cmd_t 框架，自己在 on_start 里解析 args（ros_scanf / str_parse / 自解析）。
 * 不再有 argc/argv 封套。
 *
 * 命令自己的动态资源走 cmd_ctx_t（deadline/remain）；命令级额外数据
 * 可以静态存储（见 builtin_sleep 的说明），也可以 malloc/free（on_start 分配 → on_stop 释放）。
 *
 * exit 命令返回 CMD_EXIT_RC (-999)，terminal_exec_line 识别到它就 terminal_stop
 * 且不打印 error= 提示，和正常 error 码区分开。
 *
 * 命令表 s_builtin 是静态常量数组（编译期构造），cmd_builtin_register() 循环注册。
 * app 层可以在 terminal_init 之前 cmd_register 同名命令来覆盖内置（例如自定义 help）。
 */

#include "cmd_builtin.h"
#include "command.h"
#include "terminal.h"
#include "version.h"

#include "ros.h"
#include "log.h"
#include "ros_mem.h"
#include "ros_stats.h"
#include "ros_task.h"
#include "strconv.h"
#include "strings.h"

#include <string.h>

/* ============================== 私有工具 ============================== */

/*
 * find_task - 解析 "#tid" 或任务名，返回 ros_task_t*
 *
 * arg 形式：
 *   "#12"     → 按 tid == 12 匹配
 *   "modbus"  → 按 strcmp(name, "modbus") 匹配（大小写敏感）
 *
 * 返回 NULL：格式非法 / 没找到 / 传入 NULL / 空串。
 */
static ros_task_t *find_task(const char *arg)
{
    ros_task_t *task;
    uint32_t v = 0U;

    if (arg == NULL || arg[0] == '\0') return NULL;

    /* "#tid" 形式：数字必须合法 */
    if (arg[0] == '#') {
        if (!strconv_to_uint(arg + 1, &v)) return NULL;
        for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
            if (task->tid == (uint16_t)v) return task;
        }
        return NULL;
    }

    /* 任务名形式：遍历比较 name 指针指向的串 */
    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        if (task->name != NULL && strcmp(task->name, arg) == 0) return task;
    }
    return NULL;
}

/* ros_task_state_e → 可读串，ps/state 命令用 */
static const char *task_state_name(ros_task_state_e s)
{
    switch (s) {
    case ROS_TASK_READY:      return "READY";
    case ROS_TASK_RUNNING:    return "RUNNING";
    case ROS_TASK_BLOCKED:
    case ROS_TASK_DELAYED:    return "BLOCKED";
    case ROS_TASK_SUSPENDED:  return "SUSPENDED";
    case ROS_TASK_TERMINATED: return "DELETED";
    default:                  return "?";
    }
}

/* ============================== help ============================== */

/*
 * help [cmd] - 列出所有命令，或查单条命令的 desc
 *
 * on_start 里：
 *   - args==NULL 或 "" → 遍历 s_cmd_table，打印每行命令名 + desc
 *   - args 非空 → cmd_find(args)，只打一行（没找到提示 unknown）
 */
static int builtin_help_start(cmd_ctx_t *ctx, const char *args)
{
    (void)ctx;
    if (args != NULL && args[0] != '\0') {
        const cmd_t *c = cmd_find(args);
        if (c != NULL) {
            cmd_printf(ctx, "%-10s %s\n", c->name, c->desc ? c->desc : "");
        } else {
            cmd_printf(ctx, "unknown command: %s\n", args);
        }
    } else {
        uint32_t i, n = map_size(&s_cmd_table);
        const map_item_t *it;

        cmd_printf(ctx, "commands:\n");
        for (i = 0U; i < n; i++) {
            it = map_at(&s_cmd_table, i);
            if (it != NULL) {
                const cmd_t *c = (const cmd_t *)it->value;
                cmd_printf(ctx, "  %-10s %s\n", it->key,
                           (c != NULL && c->desc != NULL) ? c->desc : "");
            }
        }
    }
    return 0;
}

/* ============================== ver ============================== */

/*
 * ver - 打印 PROJECT 名 + version_format() 生成的版本串
 */
static int builtin_ver_start(cmd_ctx_t *ctx, const char *args)
{
    char buf[256];
    int n;

    (void)args; (void)ctx;
    cmd_printf(ctx, "%s\n", PROJECT);
    n = version_format(buf, sizeof(buf));
    if (n > 0) {
        cmd_printf(ctx, "%s\n", buf);
    }
    return 0;
}

/* ============================== echo ============================== */

/*
 * echo [text...] - 把 args 原样打印（哪怕是空串）
 */
static int builtin_echo_start(cmd_ctx_t *ctx, const char *args)
{
    (void)ctx;
    cmd_printf(ctx, "%s\n", args != NULL ? args : "");
    return 0;
}

/* ============================== ps ============================== */

/*
 * ps - 列出所有任务（跳过 TERMINATED）
 *
 * 输出列：TID / NAME / PRIO / STATE / STACK / CPU%
 * CPU% 来自 ros_task_cpu_permille(task)，permille / 10.0 显示。
 */
static int builtin_ps_start(cmd_ctx_t *ctx, const char *args)
{
    ros_task_t *task;

    (void)args; (void)ctx;
    cmd_printf(ctx, "TID  NAME          PRIO  STATE      STACK   CPU%%\n");
    cmd_printf(ctx, "---  ------------  ----  ---------  ------  -----\n");
    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        if (task->state == ROS_TASK_TERMINATED) continue;
        {
            uint32_t pm = ros_task_cpu_permille(task);
            cmd_printf(ctx, "%3u  %-13s %4u  %-10s %6u  %u.%u\n",
                       (unsigned)task->tid,
                       task->name != NULL ? task->name : "?",
                       (unsigned)task->priority,
                       task_state_name(task->state),
                       (unsigned)task->stack_size,
                       (unsigned)(pm / 10U), (unsigned)(pm % 10U));
        }
    }
    return 0;
}

/* ============================== kill ============================== */

/*
 * kill <id|name|#tid>
 *   - 纯数字 id：停止对应的终端异步任务（job）
 *   - "#tid" 或任务名：销毁 ROS 任务
 *
 * 拒绝 kill ros_current_task（自杀）和 ros_idle_task（系统保护）。
 */
static int builtin_kill_start(cmd_ctx_t *ctx, const char *args)
{
    ros_task_t *task;
    terminal_t *term = terminal_current();
    uint32_t id;

    (void)ctx;
    if (args == NULL || args[0] == '\0') {
        cmd_printf(ctx, "usage: kill <job-id|name|#tid>\n");
        return -1;
    }
    /* 纯数字 → 终端异步任务 */
    if (term != NULL && strconv_to_uint(args, &id)) {
        if (terminal_job_stop(term, (int)id) != 0) {
            cmd_printf(ctx, "no such job: %u\n", (unsigned)id);
            return -1;
        }
        cmd_printf(ctx, "job %u stopped\n", (unsigned)id);
        return 0;
    }
    task = find_task(args);
    if (task == NULL) {
        cmd_printf(ctx, "task %s not found\n", args);
        return -1;
    }
    if (task == ros_current_task || task == ros_idle_task) {
        cmd_printf(ctx, "refusing to kill this task\n");
        return -1;
    }
    if (ros_task_destroy(task) != ROS_OK) {
        cmd_printf(ctx, "task busy or static\n");
        return -1;
    }
    cmd_printf(ctx, "task %s deleted\n", args);
    return 0;
}

/* ============================== pause / resume ============================== */

/*
 * pause <id|name|#tid>
 *   - 纯数字 id：暂停终端异步任务（cmd_pause，sleep 等可停留）
 *   - "#tid" 或任务名：挂起 ROS 任务（ros_task_suspend）
 * resume 同理（cmd_resume / ros_task_resume）。
 */
static int builtin_pause_start(cmd_ctx_t *ctx, const char *args)
{
    ros_task_t *task;
    terminal_t *term = terminal_current();
    uint32_t id;

    (void)ctx;
    if (args == NULL || args[0] == '\0') {
        cmd_printf(ctx, "usage: pause <job-id|name|#tid>\n");
        return -1;
    }
    if (term != NULL && strconv_to_uint(args, &id)) {
        if (terminal_job_pause(term, (int)id) != 0) {
            cmd_printf(ctx, "no such job: %u (or not pausable)\n", (unsigned)id);
            return -1;
        }
        cmd_printf(ctx, "job %u paused\n", (unsigned)id);
        return 0;
    }
    task = find_task(args);
    if (task == NULL) {
        cmd_printf(ctx, "task %s not found\n", args);
        return -1;
    }
    if (task == ros_current_task || task == ros_idle_task) {
        cmd_printf(ctx, "refusing to pause this task\n");
        return -1;
    }
    if (ros_task_suspend(task) != ROS_OK) {
        cmd_printf(ctx, "task cannot be paused\n");
        return -1;
    }
    return 0;
}

static int builtin_resume_start(cmd_ctx_t *ctx, const char *args)
{
    ros_task_t *task;
    terminal_t *term = terminal_current();
    uint32_t id;

    (void)ctx;
    if (args == NULL || args[0] == '\0') {
        cmd_printf(ctx, "usage: resume <job-id|name|#tid>\n");
        return -1;
    }
    if (term != NULL && strconv_to_uint(args, &id)) {
        if (terminal_job_resume(term, (int)id) != 0) {
            cmd_printf(ctx, "no such job: %u (or not paused)\n", (unsigned)id);
            return -1;
        }
        cmd_printf(ctx, "job %u resumed\n", (unsigned)id);
        return 0;
    }
    task = find_task(args);
    if (task == NULL) {
        cmd_printf(ctx, "task %s not found\n", args);
        return -1;
    }
    if (ros_task_resume(task) != ROS_OK) {
        cmd_printf(ctx, "task is not suspended\n");
        return -1;
    }
    return 0;
}

/* ============================== jobs / bg ============================== */

/*
 * jobs - 列出终端异步任务（ID / 命令名 / 状态 / 剩余毫秒）
 */
static int builtin_jobs_start(cmd_ctx_t *ctx, const char *args)
{
    terminal_t *term = terminal_current();

    (void)args; (void)ctx;
    if (term == NULL) {
        cmd_printf(ctx, "no active terminal\n");
        return -1;
    }
    if (terminal_job_count(term) == 0) {
        cmd_printf(ctx, "no running jobs\n");
        return 0;
    }
    terminal_jobs_dump(term, ros_stdio());
    return 0;
}

/*
 * bg <cmd> [args] - 异步启动另一个命令（占一个 job 槽）
 *
 * 例：bg sleep 5000   → 后台 sleep，可用 jobs/pause/resume/kill 操作
 */
static int builtin_bg_start(cmd_ctx_t *ctx, const char *args)
{
    terminal_t *term = terminal_current();
    char buf[TERMINAL_LINE_MAX];
    int rc;

    (void)ctx;
    if (term == NULL) {
        cmd_printf(ctx, "no active terminal\n");
        return -1;
    }
    if (args == NULL || args[0] == '\0') {
        cmd_printf(ctx, "usage: bg <cmd> [args]\n");
        return -1;
    }
    str_copy(buf, sizeof(buf), args);
    rc = terminal_exec_line(term, buf);
    if (rc > 0) {
        return 0;                   /* 异步任务已启动 */
    }
    if (rc == 0) {
        cmd_printf(ctx, "%s finished immediately\n", args);
        return 0;
    }
    return -1;
}

/* ============================== mem ============================== */

/*
 * mem - 打 heap 统计
 *
 * 从 ros_mem_get_info 取 ros_mem_info_t：
 *   total_bytes / used_bytes / free_bytes / max_free_bytes / untracked_bytes
 * total_bytes > 0 时按 "used/total, free X" 格式；否则只打 "used X"。
 * untracked_bytes 单独一行（不在任务上下文里分配的内存）。
 */
static int builtin_mem_start(cmd_ctx_t *ctx, const char *args)
{
    ros_mem_info_t mem;

    (void)args; (void)ctx;
    memset(&mem, 0, sizeof(mem));
    if (ros_mem_get_info(&mem) != 0) {
        cmd_printf(ctx, "heap: n/a\n");
        return 0;
    }
    if (mem.total_bytes > 0U) {
        cmd_printf(ctx, "heap: %u/%u B, free %u B (max block %u B)\n",
                   (unsigned)mem.used_bytes, (unsigned)mem.total_bytes,
                   (unsigned)mem.free_bytes, (unsigned)mem.max_free_bytes);
    } else {
        cmd_printf(ctx, "heap: %u B used\n", (unsigned)mem.used_bytes);
    }
    if (mem.untracked_bytes > 0U) {
        cmd_printf(ctx, "heap-sys: %u B (no task context)\n",
                   (unsigned)mem.untracked_bytes);
    }
    return 0;
}

/* ============================== state ============================== */

/*
 * state - 一次性快照：tasks / cpu / mem
 *
 * tasks: 遍历 ros_task_first/next 分类计数
 * cpu:   ros_idle_task 的 cpu_permille → 反算 busy%
 *        uptime = sys.tick_count / 1000
 *        ctx_switches 来自 ros_stats_get
 * mem:   同 builtin_mem
 */
static int builtin_state_start(cmd_ctx_t *ctx, const char *args)
{
    uint32_t ready = 0U, running = 0U, blocked = 0U, suspended = 0U, total = 0U;
    ros_stats_t sys;
    ros_task_t *task;
    uint32_t idle_pm, busy_pm;
    ros_mem_info_t mem;

    (void)args; (void)ctx;

    for (task = ros_task_first(); task != NULL; task = ros_task_next(task)) {
        if (task->state == ROS_TASK_TERMINATED) continue;
        total++;
        switch (task->state) {
        case ROS_TASK_READY:     ready++; break;
        case ROS_TASK_RUNNING:   running++; break;
        case ROS_TASK_BLOCKED:
        case ROS_TASK_DELAYED:   blocked++; break;
        case ROS_TASK_SUSPENDED: suspended++; break;
        default: break;
        }
    }
    cmd_printf(ctx, "tasks: %u (RUN=%u READY=%u BLOCK=%u SUSP=%u)\n",
               (unsigned)total, (unsigned)running, (unsigned)ready,
               (unsigned)blocked, (unsigned)suspended);

    memset(&sys, 0, sizeof(sys));
    (void)ros_stats_get(&sys);
    /* idle 任务 CPU permille = 空闲百分比的千分比；busy = 1000 - idle */
    idle_pm = (ros_idle_task != NULL) ? ros_task_cpu_permille(ros_idle_task) : 0U;
    busy_pm = (idle_pm <= 1000U) ? (1000U - idle_pm) : 0U;
    cmd_printf(ctx, "cpu: %u.%u%% busy, uptime=%us, ctx=%u\n",
               (unsigned)(busy_pm / 10U), (unsigned)(busy_pm % 10U),
               (unsigned)(sys.tick_count / 1000U), (unsigned)sys.ctx_switches);

    memset(&mem, 0, sizeof(mem));
    if (ros_mem_get_info(&mem) == 0) {
        if (mem.total_bytes > 0U) {
            cmd_printf(ctx, "heap: %u/%u B, free %u B\n",
                       (unsigned)mem.used_bytes, (unsigned)mem.total_bytes,
                       (unsigned)mem.free_bytes);
        } else {
            cmd_printf(ctx, "heap: %u B used\n", (unsigned)mem.used_bytes);
        }
    }
    return 0;
}

/* ============================== sleep (持续命令 demo) ============================== */
/*
 * sleep <ms> - 暂停指定毫秒（cmd_t 持续命令的完整 demo）
 *
 * 没有自定义 ctx——只用 cmd_ctx_t 自带字段：
 *   on_start  → ctx->deadline = ros_tick_get() + ms
 *   on_tick   → 返回 0（让 cmd_tick 按 deadline 推进）
 *   on_pause  → ctx->remain = deadline - now（覆盖默认逻辑，语义等价）
 *   on_resume → ctx->deadline = now + remain
 *   on_stop   → NULL（没有动态资源要清理）
 *
 * 暂停/恢复命令（pause/resume）暂停的是 ROS 任务本身；
 * sleep 的 on_pause 回调是"命令级暂停"，只停 deadline 计时，ROS 任务还在跑。
 * 两者语义不同。
 *
 * 如果需要同步延时（忽略 pause），sleep 命令直接同步 ros_sleep_ms(ms) 即可，
 * 无需持续命令框架；这里用持续框架只是展示。
 */

static int builtin_sleep_start(cmd_ctx_t *ctx, const char *args)
{
    uint32_t ms = 0U;

    if (args == NULL || args[0] == '\0' || !strconv_to_uint(args, &ms)) {
        cmd_printf(ctx, "usage: sleep <ms>\n");
        return -1;
    }
    ctx->deadline = ros_tick_get() + ms;
    cmd_printf(ctx, "sleep %ums\n", (unsigned)ms);
    return 0;
}

/* on_tick 返回 0：cmd_tick 会继续查 deadline，到期自动 finished */
static int builtin_sleep_tick(cmd_ctx_t *ctx)
{
    (void)ctx;
    return 0;
}

/* on_pause：显式算 remain（和 cmd_pause 默认逻辑等价，但命令可以自定义策略） */
static int builtin_sleep_pause(cmd_ctx_t *ctx)
{
    if (ctx->deadline > ros_tick_get()) {
        ctx->remain = ctx->deadline - ros_tick_get();
    }
    return 0;
}

/* on_resume：命令级恢复（重新起 deadline） */
static int builtin_sleep_resume(cmd_ctx_t *ctx)
{
    ctx->deadline = ros_tick_get() + ctx->remain;
    return 0;
}

/* ============================== wait (占位) ============================== */
/*
 * wait - 占位：terminal 层没有 roshell 的异步命令池，wait 没意义。
 * 保留接口只是为了和 roshell 命令集对齐；真要等命令结束需要先引入命令池。
 */
static int builtin_wait_start(cmd_ctx_t *ctx, const char *args)
{
    (void)args; (void)ctx;
    cmd_printf(ctx, "wait: terminal 层暂不支持（需要命令池）\n");
    return -1;
}

/* ============================== exit ============================== */
/*
 * exit / quit - 退出终端
 *
 * 返回 CMD_EXIT_RC = -999，terminal_exec_line 内部识别到这个码
 * → terminal_stop() + 正常返回 0（不打印 error）。
 *
 * cmd_builtin_register 只注册了 "exit"；"quit" 可以通过 app 层
 * cmd_register 别名覆盖，或者以后加进 s_builtin 表。
 */
static int builtin_exit_start(cmd_ctx_t *ctx, const char *args)
{
    (void)args; (void)ctx;
    cmd_printf(ctx, "bye\n");
    return CMD_EXIT_RC;
}

/* ============================== log ============================== */

static const char *log_level_name(int level)
{
    switch (level) {
    case LOG_LEVEL_DEBUG: return "debug";
    case LOG_LEVEL_INFO:  return "info";
    case LOG_LEVEL_WARN:  return "warn";
    case LOG_LEVEL_ERROR: return "error";
    case LOG_LEVEL_FATAL: return "fatal";
    case LOG_LEVEL_NONE:  return "none";
    default:              return "?";
    }
}

/*
 * log [level] - 查看/设置日志等级
 *
 *   log                              显示当前等级
 *   log debug|info|warn|error|fatal|none
 *   log 0..5                         对应 LOG_LEVEL_*
 */
static int builtin_log_start(cmd_ctx_t *ctx, const char *args)
{
    int level = -1;

    if (args == NULL || args[0] == '\0') {
        cmd_printf(ctx, "log: %s (%d)\n",
                   log_level_name(log_get_level()), log_get_level());
        return 0;
    }
    if (str_icmp(args, "debug")) {
        level = LOG_LEVEL_DEBUG;
    } else if (str_icmp(args, "info")) {
        level = LOG_LEVEL_INFO;
    } else if (str_icmp(args, "warn") || str_icmp(args, "warning")) {
        level = LOG_LEVEL_WARN;
    } else if (str_icmp(args, "error")) {
        level = LOG_LEVEL_ERROR;
    } else if (str_icmp(args, "fatal")) {
        level = LOG_LEVEL_FATAL;
    } else if (str_icmp(args, "none") || str_icmp(args, "off")) {
        level = LOG_LEVEL_NONE;
    } else {
        uint32_t v;

        if (strconv_to_uint(args, &v) && v <= (uint32_t)LOG_LEVEL_NONE) {
            level = (int)v;
        }
    }
    if (level < 0) {
        cmd_printf(ctx, "usage: log [debug|info|warn|error|fatal|none|0-5]\n");
        return -1;
    }
    log_set_level(level);
    cmd_printf(ctx, "log: %s (%d)\n", log_level_name(level), level);
    return 0;
}

/* ============================== 命令表 ============================== */

/*
 * s_builtin - 静态常量命令表（编译期构造）
 *
 * 所有命令都用 NULL 表示"该回调不需要"。
 * 表内顺序不影响 cmd_register 顺序（map 是无序的），
 * 只是帮助人读。
 *
 * 扩展方式：在下面加一条 { name, desc, start, tick, pause, resume, stop }
 * 然后重新编译即可；命令会自动进 s_cmd_table。
 */
static const cmd_t s_builtin[] = {
    /* name      desc                                    on_start             on_tick on_pause on_resume on_stop */
    { "help",   "show command list or help <cmd>",       builtin_help_start,  NULL,   NULL,    NULL,     NULL },
    { "ver",    "show build version",                    builtin_ver_start,   NULL,   NULL,    NULL,     NULL },
    { "echo",   "echo <text>",                           builtin_echo_start,  NULL,   NULL,    NULL,     NULL },
    { "ps",     "list ros tasks",                         builtin_ps_start,    NULL,   NULL,    NULL,     NULL },
    { "jobs",   "list async jobs",                        builtin_jobs_start,  NULL,   NULL,    NULL,     NULL },
    { "bg",     "bg <cmd> [args]: run cmd asynchronously",builtin_bg_start,    NULL,   NULL,    NULL,     NULL },
    { "kill",   "kill <job-id|name|#tid>",                builtin_kill_start,  NULL,   NULL,    NULL,     NULL },
    { "pause",  "pause <job-id|name|#tid>",               builtin_pause_start, NULL,   NULL,    NULL,     NULL },
    { "resume", "resume <job-id|name|#tid>",              builtin_resume_start,NULL,   NULL,    NULL,     NULL },
    { "mem",    "show heap info",                         builtin_mem_start,   NULL,   NULL,    NULL,     NULL },
    { "state",  "show system state (tasks/cpu/mem)",      builtin_state_start, NULL,   NULL,    NULL,     NULL },
    { "log",    "show/set log level [debug|info|warn|error|fatal|none|0-5]", builtin_log_start, NULL, NULL, NULL, NULL },
    { "sleep",  "sleep <ms> (pausable async job)",        builtin_sleep_start, builtin_sleep_tick, builtin_sleep_pause, builtin_sleep_resume, NULL },
    { "wait",   "wait (not supported in terminal)",       builtin_wait_start,  NULL,   NULL,    NULL,     NULL },
    { "exit",   "exit terminal",                          builtin_exit_start,  NULL,   NULL,    NULL,     NULL },
};

/*
 * cmd_builtin_register - 一次性把所有内置命令注册进 s_cmd_table
 *
 * terminal_init 内部会调它（幂等：s_builtin_registered 保证一次）。
 * app 层也可以自己先 cmd_table_init() + cmd_register 自定义命令，
 * 再 terminal_init()，自定义命令会保留（除非同名被内置覆盖）。
 *
 * 返回 0 全部注册成功；-1 任一 cmd_register 失败。
 */
int cmd_builtin_register(void)
{
    uint32_t i;
    int rc;

    if (cmd_table_init() != 0) return -1;
    for (i = 0U; i < (uint32_t)(sizeof(s_builtin) / sizeof(s_builtin[0])); i++) {
        rc = cmd_register(&s_builtin[i]);
        if (rc != 0) return rc;
    }
    return 0;
}

/* 返回内置命令的数量（sizeof s_builtin 数组元素数） */
uint32_t cmd_builtin_count(void)
{
    return (uint32_t)(sizeof(s_builtin) / sizeof(s_builtin[0]));
}
