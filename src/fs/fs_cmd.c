/*
 * fs_cmd.c - 通用文件系统 Shell 命令（基于 VFS）
 * ============================================================================
 *
 * 命令：pwd / cd / ls / cat / mkdir / rmdir / rm / stat / df / put / run / format
 * 不直接依赖具体后端，挂载点由 VFS 前缀分发决定。
 * run 从文件系统加载脚本，在独立任务中执行（见下方 run 段落）。
 *
 * 当前目录（cwd）由命令上下文 cmd_ctx_t.cwd 提供（terminal / roshell 各自持久化），默认 "/"。
 * 除 format 外，所有路径参数都支持相对路径（相对 cwd），
 * 并会规范化 "." / ".." 与重复斜杠后再交给 VFS。
 */

#include "fs_cmd.h"

#include "ros.h"
#include "command.h"
#include "vfs.h"

#include <string.h>

/* ls 递归深度与单层最多下探的子目录数（限制栈占用） */
#define LS_MAX_DEPTH   2U
#define LS_MAX_CHILD   4U

/*
 * 把输入路径解析为绝对路径并规范化。
 * in 为空时取 cwd；相对路径拼接到 cwd 之后（cwd 为 NULL 时按 "/" 处理）。
 * out 保证以 '/' 开头，形如 "/"、"/a"、"/a/b"。
 */
static void fs_path_abs(const char *cwd, const char *in, char *out, uint32_t cap)
{
    const char *p;
    uint32_t n = 0U;

    if (out == NULL || cap < 2U) {
        return;
    }
    out[0] = '\0';

    if (in == NULL || in[0] == '\0') {
        in = ".";
    }

    if (in[0] != '/') {
        if (cwd == NULL || cwd[0] == '\0') {
            cwd = "/";
        }
        while (*cwd != '\0' && n + 1U < cap) {
            out[n++] = *cwd++;
        }
        out[n] = '\0';
    }

    p = in;
    while (*p != '\0') {
        const char *seg;
        uint32_t len;

        while (*p == '/') {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        seg = p;
        while (*p != '\0' && *p != '/') {
            p++;
        }
        len = (uint32_t)(p - seg);

        if (len == 1U && seg[0] == '.') {
            continue;
        }
        if (len == 2U && seg[0] == '.' && seg[1] == '.') {
            while (n > 0U && out[n - 1U] != '/') {
                n--;
            }
            if (n > 0U) {
                n--;
            }
            out[n] = '\0';
            continue;
        }
        if (n + len + 2U > cap) {
            break;                          /* 超长：忽略剩余部分 */
        }
        if (n == 0U || out[n - 1U] != '/') {
            out[n++] = '/';
        }
        memcpy(&out[n], seg, len);
        n += len;
        out[n] = '\0';
    }

    if (n == 0U) {
        out[0] = '/';
        out[1] = '\0';
    }
}

/* 拼接目录与名称；超长返回 -1 */
static int fs_path_join(const char *dir, const char *name, char *out,
                        uint32_t cap)
{
    size_t dlen = strlen(dir);
    size_t nlen = strlen(name);
    uint32_t n;

    if (dlen + nlen + 2U > cap) {
        return -1;
    }
    memcpy(out, dir, dlen);
    n = (uint32_t)dlen;
    if (n == 0U || out[n - 1U] != '/') {
        out[n++] = '/';
    }
    memcpy(&out[n], name, nlen);
    n += (uint32_t)nlen;
    out[n] = '\0';
    return 0;
}

/* pwd：显示当前目录 */
static int cmd_pwd(cmd_ctx_t *ctx, const char *args)
{
    (void)args;
    cmd_printf(ctx, "%s\n", (ctx->cwd[0] != '\0') ? ctx->cwd : "/");
    return 0;
}

/* cd [path]：切换当前目录，缺省回根目录 */
static int cmd_cd(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    size_t len;
    int rc;

    if (path == NULL || path[0] == '\0') {
        path = "/";
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));

    rc = vfs_isdir(abs);
    if (rc != 1) {
        cmd_printf(ctx, "cd: %s: %s\n", abs,
                   (rc == 0) ? "not a directory" : fs_strerror(rc));
        return -1;
    }
    if (ctx->cwd[0] == '\0') {
        cmd_printf(ctx, "cd: no cwd storage\n");
        return -1;
    }
    len = strlen(abs);
    if (len + 1U > sizeof(ctx->cwd)) {
        cmd_printf(ctx, "cd: path too long\n");
        return -1;
    }
    memcpy(ctx->cwd, abs, len + 1U);
    return 0;
}

/* 递归列出目录内容 */
static void ls_dir(cmd_ctx_t *ctx, const char *path, uint32_t depth)
{
    vfs_dir_t dir;
    fs_dirent_t ent;
    char child[LS_MAX_CHILD][FS_NAME_MAX + 1];
    uint32_t count = 0U;
    uint32_t i;
    int rc;

    cmd_printf(ctx, "%s:\n", path);
    memset(&dir, 0, sizeof(dir));
    rc = vfs_opendir(path, &dir);
    if (rc != FS_OK) {
        cmd_printf(ctx, "ls: %s: %s\n", path, fs_strerror(rc));
        return;
    }

    for (;;) {
        rc = vfs_readdir(&dir, &ent);
        if (rc == 1) {
            break;                       /* 遍历结束 */
        }
        if (rc < 0) {
            cmd_printf(ctx, "ls: %s\n", fs_strerror(rc));
            break;
        }
        cmd_printf(ctx, "%c %8u  %s\n", (ent.type == FS_TYPE_DIR) ? 'd' : '-',
                   (unsigned)ent.size, ent.name);
        if (ent.type == FS_TYPE_DIR && count < LS_MAX_CHILD) {
            (void)strncpy(child[count], ent.name, FS_NAME_MAX);
            child[count][FS_NAME_MAX] = '\0';
            count++;
        }
    }
    (void)vfs_closedir(&dir);

    if (depth >= LS_MAX_DEPTH) {
        return;
    }
    for (i = 0U; i < count; i++) {
        char sub[CMD_CWD_MAX];

        if (fs_path_join(path, child[i], sub, sizeof(sub)) == 0) {
            ls_dir(ctx, sub, depth + 1U);
        }
    }
}

/* ls [path]：列出当前目录（或指定目录）及子目录内容 */
static int cmd_ls(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    char abs[CMD_CWD_MAX];
    const char *path = (argc >= 1) ? argv[0] : NULL;

    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    ls_dir(ctx, abs, 0U);
    return 0;
}

/* cat <path>：按原始字节输出文件内容 */
static int cmd_cat(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    vfs_file_t f;
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    uint8_t buf[128];
    stream_t *out = (ctx->out != NULL) ? ctx->out : ros_stdio();
    int n;
    int rc;

    if (path == NULL) {
        cmd_printf(ctx, "usage: cat <path>\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));

    memset(&f, 0, sizeof(f));
    rc = vfs_open(abs, FS_O_RDONLY, &f);
    if (rc != FS_OK) {
        cmd_printf(ctx, "cat: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }

    while ((n = vfs_read(&f, buf, sizeof(buf))) > 0) {
        (void)stream_write(out, buf, (uint32_t)n);
    }
    if (n < 0) {
        cmd_printf(ctx, "\ncat: %s\n", fs_strerror(n));
    }
    (void)vfs_close(&f);
    return (n < 0) ? -1 : 0;
}

/* mkdir <path> */
static int cmd_mkdir(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    int rc;

    if (path == NULL) {
        cmd_printf(ctx, "usage: mkdir <path>\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    rc = vfs_mkdir(abs);
    if (rc != FS_OK) {
        cmd_printf(ctx, "mkdir: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    return 0;
}

/* rm <path>：删除文件 */
static int cmd_rm(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    int rc;

    if (path == NULL) {
        cmd_printf(ctx, "usage: rm <path>\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    rc = vfs_unlink(abs);
    if (rc == FS_ERR_ISDIR) {
        cmd_printf(ctx, "rm: %s: is a directory (use rmdir)\n", abs);
        return -1;
    }
    if (rc != FS_OK) {
        cmd_printf(ctx, "rm: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    return 0;
}

/* rmdir <path>：删除空目录 */
static int cmd_rmdir(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    int rc;

    if (path == NULL) {
        cmd_printf(ctx, "usage: rmdir <path>\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    rc = vfs_rmdir(abs);
    if (rc != FS_OK) {
        cmd_printf(ctx, "rmdir: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    return 0;
}

/* stat <path>：显示属性 */
static int cmd_stat(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    fs_stat_t st;
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    int rc;

    if (path == NULL) {
        cmd_printf(ctx, "usage: stat <path>\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    rc = vfs_stat(abs, &st);
    if (rc != FS_OK) {
        cmd_printf(ctx, "stat: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    cmd_printf(ctx, "%s: type=%s size=%u\n", st.name,
               (st.type == FS_TYPE_DIR) ? "dir" : "file",
               (unsigned)st.size);
    return 0;
}

/* df [path]：显示空间统计，默认当前目录 */
static int cmd_df(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    fs_statfs_t st;
    const char *path = (argc >= 1) ? argv[0] : NULL;
    char abs[CMD_CWD_MAX];
    int rc;

    fs_path_abs(ctx->cwd, path, abs, sizeof(abs));
    rc = vfs_statfs(abs, &st);
    if (rc != FS_OK) {
        cmd_printf(ctx, "df: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    cmd_printf(ctx, "total=%uKB used=%uKB free=%uKB blocks=%u used_blocks=%u\n",
               (unsigned)(st.total_bytes / 1024U),
               (unsigned)(st.used_bytes / 1024U),
               (unsigned)(st.free_bytes / 1024U),
               (unsigned)st.total_blocks, (unsigned)st.used_blocks);
    return 0;
}

/*
 * put <path> <text>...：创建/覆盖文件。
 *
 * 文本由第 2 个实参起的所有词组成，词间补一个空格——否则无法生成
 * 带空格的内容，而脚本行（如 "sleep 500"、"ls /a"）几乎都需要空格。
 * 因为要接收可变数量的实参，这里不使用参数表（parsed 为 NULL），
 * 改为直接读 argv，避免多余实参被判为 RS_ARGS_ERR_EXTRA。
 */
static int cmd_put(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[8];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 8);
    vfs_file_t f;
    char abs[CMD_CWD_MAX];
    uint32_t written = 0U;
    int i;
    int rc;

    if (argc < 2) {
        cmd_printf(ctx, "usage: put <path> <text>...\n");
        return -1;
    }
    fs_path_abs(ctx->cwd, argv[0], abs, sizeof(abs));

    memset(&f, 0, sizeof(f));
    rc = vfs_open(abs, FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY, &f);
    if (rc != FS_OK) {
        cmd_printf(ctx, "put: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    for (i = 1; i < argc; i++) {
        uint32_t len;
        int32_t n;

        if (i > 1) {
            if (vfs_write(&f, " ", 1U) != 1) {
                goto write_fail;
            }
            written++;
        }
        len = (uint32_t)strlen(argv[i]);
        n = vfs_write(&f, argv[i], len);
        if (n != (int32_t)len) {
            goto write_fail;
        }
        written += len;
    }
    (void)vfs_close(&f);
    cmd_printf(ctx, "put: %u bytes -> %s\n", (unsigned)written, abs);
    return 0;

write_fail:
    (void)vfs_close(&f);
    cmd_printf(ctx, "put: %s: write failed\n", abs);
    return -1;
}

/* format [path]：格式化挂载点（清空数据），默认根挂载点 */
static int cmd_format(cmd_ctx_t *ctx, const char *args)
{
    char abuf[CMD_CWD_MAX];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *path = (argc >= 1) ? argv[0] : NULL;
    int rc;

    if (path == NULL || path[0] == '\0') {
        path = "/";
    }
    rc = vfs_format(path);
    if (rc != FS_OK) {
        cmd_printf(ctx, "format: %s: %s\n", path, fs_strerror(rc));
        return -1;
    }
    cmd_printf(ctx, "format: %s done\n", path);
    return 0;
}

static const cmd_t s_pwd_def = {
    "pwd", "print working directory", cmd_pwd, NULL, NULL, NULL, NULL
};

static const cmd_t s_cd_def = {
    "cd", "change working directory [path]", cmd_cd, NULL, NULL, NULL, NULL
};

static const cmd_t s_ls_def = {
    "ls", "list directory recursively [path]", cmd_ls, NULL, NULL, NULL, NULL
};

static const cmd_t s_cat_def = {
    "cat", "print file contents <path>", cmd_cat, NULL, NULL, NULL, NULL
};

static const cmd_t s_mkdir_def = {
    "mkdir", "create directory <path>", cmd_mkdir, NULL, NULL, NULL, NULL
};

static const cmd_t s_rm_def = {
    "rm", "remove file <path>", cmd_rm, NULL, NULL, NULL, NULL
};

static const cmd_t s_rmdir_def = {
    "rmdir", "remove empty directory <path>", cmd_rmdir, NULL, NULL, NULL, NULL
};

static const cmd_t s_stat_def = {
    "stat", "show entry attributes <path>", cmd_stat, NULL, NULL, NULL, NULL
};

static const cmd_t s_df_def = {
    "df", "show file system space usage [path]", cmd_df, NULL, NULL, NULL, NULL
};

static const cmd_t s_put_def = {
    "put", "create/overwrite file (put <path> <text>...)", cmd_put,
    NULL, NULL, NULL, NULL
};

static const cmd_t s_format_def = {
    "format", "format mount point [path]", cmd_format, NULL, NULL, NULL, NULL
};

int fs_cmd_register(void)
{
    int rc = 0;

    rc |= cmd_register(&s_pwd_def);
    rc |= cmd_register(&s_cd_def);
    rc |= cmd_register(&s_ls_def);
    rc |= cmd_register(&s_cat_def);
    rc |= cmd_register(&s_mkdir_def);
    rc |= cmd_register(&s_rm_def);
    rc |= cmd_register(&s_rmdir_def);
    rc |= cmd_register(&s_stat_def);
    rc |= cmd_register(&s_df_def);
    rc |= cmd_register(&s_put_def);
    rc |= cmd_register(&s_format_def);
    return (rc == 0) ? 0 : -1;
}
