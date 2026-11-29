/*
 * ymodem_cmd.c - rz / sz 命令（YMODEM over 会话字节流，落盘用 VFS）
 *
 * 字节通道：会话 raw 模式（rs_repl_raw_read/write），因此 PC 与 STM32 都能用，
 * 不需要直接操作串口或 stdin。
 *
 * 存储：rz 写到 VFS（FS_O_CREAT|TRUNC，失败回滚删除）；sz 从 VFS 读。
 *
 * 并发：ymodem.c 内部用静态包缓冲，同一时刻只允许一个传输，这里用互斥量
 * 串行化；第二个 rz/sz 立即返回 busy。
 */

#include "ymodem_cmd.h"
#include "ymodem.h"
#include "roshell_io.h"
#include "roshell_repl.h"
#include "roshell_cmd.h"
#include "ros.h"
#include "fs.h"
#include "vfs.h"

#include <string.h>

/* 单次传输的互斥（ymodem.c 的包缓冲不是可重入的） */
static ros_mutex_t s_ym_lock;
static bool        s_ym_ready;

static int ym_lock_init(void)
{
    if (s_ym_ready) {
        return 0;
    }
    if (ros_mutex_init(&s_ym_lock) != ROS_OK) {
        return -1;
    }
    s_ym_ready = true;
    return 0;
}

/* ------------------------------ 会话字节通道 ------------------------------ */

static int ym_ctx_read(void *ctx, uint8_t *buf, uint32_t len, uint32_t timeout_ms)
{
    return rs_repl_raw_read((roshell_t *)ctx, buf, len, timeout_ms);
}

static int ym_ctx_write(void *ctx, const uint8_t *buf, uint32_t len)
{
    return rs_repl_raw_write((roshell_t *)ctx, buf, len);
}

/* ------------------------------ 路径处理 ------------------------------ */

/* 取 basename（去掉目录部分，避免对端用 ../ 越权写） */
static const char *ym_basename(const char *path)
{
    const char *p = path;
    const char *base = path;

    while (*p != '\0') {
        if (*p == '/' || *p == '\\') {
            base = p + 1;
        }
        p++;
    }
    return base;
}

/* 拼接绝对路径：name 为相对名时挂到 cwd 下 */
static void ym_join(const char *cwd, const char *name, char *out, uint32_t cap)
{
    uint32_t n = 0U;

    if (cap < 2U) {
        return;
    }
    out[0] = '\0';
    if (name == NULL || name[0] == '\0') {
        return;
    }
    if (name[0] != '/') {
        const char *c = (cwd != NULL) ? cwd : "/";

        while (*c != '\0' && n + 2U < cap) {
            out[n++] = *c++;
        }
        if (n == 0U || out[n - 1U] != '/') {
            out[n++] = '/';
        }
    }
    while (*name != '\0' && n + 1U < cap) {
        out[n++] = *name++;
    }
    out[n] = '\0';
}

/* ------------------------------ 接收端落盘 ------------------------------ */

typedef struct {
    const char *cwd;                        /* 会话工作目录 */
    const char *fixed;                      /* 非 NULL：忽略对端文件名，写到这里 */
    char        abs[RS_CWD_MAX];            /* 实际打开的绝对路径（错误提示用） */
    vfs_file_t  file;
    bool        opened;
} ym_vfs_sink_t;

static int ym_vfs_open(void *ctx, const char *name, uint32_t size, void **fh)
{
    ym_vfs_sink_t *s = (ym_vfs_sink_t *)ctx;
    int rc;

    (void)size;
    if (s->fixed != NULL && s->fixed[0] != '\0') {
        ym_join(s->cwd, s->fixed, s->abs, sizeof(s->abs));
    } else {
        ym_join(s->cwd, ym_basename(name), s->abs, sizeof(s->abs));
    }
    memset(&s->file, 0, sizeof(s->file));
    rc = vfs_open(s->abs, FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY, &s->file);
    if (rc != FS_OK) {
        return -1;
    }
    s->opened = true;
    *fh = &s->file;
    return 0;
}

static int ym_vfs_write(void *ctx, void *fh, const void *data, uint32_t len)
{
    ym_vfs_sink_t *s = (ym_vfs_sink_t *)ctx;
    int32_t n;

    (void)fh;
    n = vfs_write(&s->file, data, len);
    return (n == (int32_t)len) ? 0 : -1;
}

static int ym_vfs_close(void *ctx, void *fh, bool ok)
{
    ym_vfs_sink_t *s = (ym_vfs_sink_t *)ctx;

    (void)fh;
    if (!s->opened) {
        return 0;
    }
    (void)vfs_close(&s->file);
    if (!ok) {
        (void)vfs_unlink(s->abs);           /* 传输失败：删掉半截文件 */
    }
    s->opened = false;
    return 0;
}

/* ------------------------------ 发送端读源 ------------------------------ */

static int ym_vfs_read(void *fh, void *buf, uint32_t len)
{
    return (int)vfs_read((vfs_file_t *)fh, buf, len);
}

/* ------------------------------ rz ------------------------------ */

static int cmd_rz(roshell_t *rs, int argc, char **argv,
                  const rs_args_parsed_t *parsed, void *user)
{
    const char *path = NULL;
    ym_vfs_sink_t sink;
    ym_sink_t sink_ops;
    ym_io_t io;
    ym_stat_t st;
    int rc;

    (void)argc;
    (void)argv;
    (void)user;

    if (rs == NULL) {
        return -1;
    }
    (void)rs_args_get_str(parsed, 0U, &path);
    if (ym_lock_init() != 0) {
        ros_puts("rz: mutex init failed");
        return -1;
    }
    if (ros_mutex_lock(&s_ym_lock, ROS_TIMEOUT_NONE) != ROS_OK) {
        ros_puts("rz: busy (another transfer in progress)");
        return -1;
    }

    memset(&sink, 0, sizeof(sink));
    sink.cwd = rs_shell_cwd(rs);
    sink.fixed = (path != NULL && path[0] != '\0') ? path : NULL;
    sink_ops.open = ym_vfs_open;
    sink_ops.write = ym_vfs_write;
    sink_ops.close = ym_vfs_close;
    sink_ops.ctx = &sink;

    io.read = ym_ctx_read;
    io.write = ym_ctx_write;
    io.ctx = rs;

    if (sink.fixed != NULL) {
        ros_printf("rz: receiving to %s, start sender now\n", sink.fixed);
    } else {
        ros_puts("rz: receiving (name from sender), start sender now");
    }

    rs_repl_set_raw(rs, true);
    rs_repl_raw_purge(rs);                  /* 丢掉进入前的残留字节 */
    rc = ym_recv(&io, &sink_ops, NULL, &st);
    rs_repl_set_raw(rs, false);
    rs_repl_raw_purge(rs);                  /* 丢掉残留字节，避免污染命令行 */
    if (rc == YM_OK) {
        ros_printf("\nrz: %s: %u bytes, %u blocks, %u retries\n",
                   sink.abs, (unsigned)st.bytes, (unsigned)st.blocks,
                   (unsigned)st.retries);
    } else {
        ros_printf("\nrz: %s: %s\n",
                   (sink.abs[0] != '\0') ? sink.abs : "(no file)",
                   ym_strerror(rc));
    }

    (void)ros_mutex_unlock(&s_ym_lock);
    return (rc == YM_OK) ? 0 : -1;
}

/* ------------------------------ sz ------------------------------ */

static int cmd_sz(roshell_t *rs, int argc, char **argv,
                  const rs_args_parsed_t *parsed, void *user)
{
    const char *path = NULL;
    char abs[RS_CWD_MAX];
    fs_stat_t stat;
    vfs_file_t f;
    ym_io_t io;
    ym_stat_t st;
    const char *base;
    int rc;

    (void)argc;
    (void)argv;
    (void)user;

    if (rs == NULL) {
        return -1;
    }
    if (!rs_args_get_str(parsed, 0U, &path) || path == NULL) {
        ros_puts("usage: sz <path>");
        return -1;
    }
    ym_join(rs_shell_cwd(rs), path, abs, sizeof(abs));

    memset(&stat, 0, sizeof(stat));
    rc = vfs_stat(abs, &stat);
    if (rc != FS_OK) {
        ros_printf("sz: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }
    if (stat.type == FS_TYPE_DIR) {
        ros_printf("sz: %s: is a directory\n", abs);
        return -1;
    }
    if (ym_lock_init() != 0) {
        ros_puts("sz: mutex init failed");
        return -1;
    }
    if (ros_mutex_lock(&s_ym_lock, ROS_TIMEOUT_NONE) != ROS_OK) {
        ros_puts("sz: busy (another transfer in progress)");
        return -1;
    }

    memset(&f, 0, sizeof(f));
    rc = vfs_open(abs, FS_O_RDONLY, &f);
    if (rc != FS_OK) {
        (void)ros_mutex_unlock(&s_ym_lock);
        ros_printf("sz: %s: %s\n", abs, fs_strerror(rc));
        return -1;
    }

    base = ym_basename(abs);
    ros_printf("sz: sending %s (%u bytes), start receiver now\n",
               base, (unsigned)stat.size);

    io.read = ym_ctx_read;
    io.write = ym_ctx_write;
    io.ctx = rs;

    rs_repl_set_raw(rs, true);
    rs_repl_raw_purge(rs);
    rc = ym_send(&io, base, stat.size, ym_vfs_read, &f, NULL, &st);
    rs_repl_set_raw(rs, false);
    rs_repl_raw_purge(rs);
    (void)vfs_close(&f);
    if (rc == YM_OK) {
        ros_printf("\nsz: %s: %u bytes, %u blocks, %u retries\n",
                   base, (unsigned)st.bytes, (unsigned)st.blocks,
                   (unsigned)st.retries);
    } else {
        ros_printf("\nsz: %s: %s\n", base, ym_strerror(rc));
    }

    (void)ros_mutex_unlock(&s_ym_lock);
    return (rc == YM_OK) ? 0 : -1;
}

/* ------------------------------ 注册 ------------------------------ */

static const rs_args_t s_rz_args[] = {
    { "path", 0, RS_ARGS_TYPE_STR, true, false, NULL,
      "target path (default: sender's file name)" }
};

static const rs_args_t s_sz_args[] = {
    { "path", 0, RS_ARGS_TYPE_STR, true, false, NULL, "file to send" }
};

static const rs_cmd_t s_rz_def = {
    "rz", "receive a file over YMODEM", "rz [path]", NULL,
    s_rz_args, 1U, cmd_rz, NULL, NULL, NULL, NULL
};

static const rs_cmd_t s_sz_def = {
    "sz", "send a file over YMODEM", "sz <path>", NULL,
    s_sz_args, 1U, cmd_sz, NULL, NULL, NULL, NULL
};

int ymodem_cmd_register(void)
{
    int rc = 0;

    rc |= rs_cmd_register(&s_rz_def);
    rc |= rs_cmd_register(&s_sz_def);
    return (rc == 0) ? 0 : -1;
}
