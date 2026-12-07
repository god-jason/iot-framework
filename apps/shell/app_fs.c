/*
 * app_fs.c - PC Shell 的文件系统后端（基于当前目录）
 * ============================================================================
 *
 * 把主机上的 files 目录挂载成 VFS 根目录 "/"：
 *   - VFS 路径 "/links.json" -> 磁盘 "files/links.json"；
 *   - 网关的连接表/设备表/物模型与配置文件都放在这里，可以直接用
 *     编辑器改，也能被其它进程（Python、抓包脚本）同时读取。
 *
 * 与旧实现（app_fs.c.bak）的区别：
 *   - 旧：MFS + mfs.img 镜像，模拟 NOR 扇区，路径在镜像内部；
 *   - 新：直接用宿主机的目录/文件，路径就是真实路径。
 *
 * 限制：
 *   - 不支持 format（目录后端没有"格式化"概念）；
 *   - 拒绝带 ".." 的路径，避免越出挂载根目录；
 *   - statfs 只给出粗略信息（宿主目录不做块统计）。
 */

#include "app_fs.h"

#include "ros.h"
#include "fs.h"
#include "vfs.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#include <direct.h>
#endif

/* 物理路径最大长度 */
#define APP_FS_PATH_MAX   512U

static struct {
    char     root[APP_FS_PATH_MAX];   /* 物理根目录 */
    uint8_t  mounted;
} s_fs;

/* 目录句柄：DIR* + 目录物理路径（用于给条目 stat） */
typedef struct {
    DIR *dir;
    char path[APP_FS_PATH_MAX];
} app_dir_t;

/* ============================== 路径处理 ============================== */

/* 路径中是否含有 ".." 组件（越界保护） */
static int path_unsafe(const char *path)
{
    const char *p = path;

    while (*p != '\0') {
        if (p[0] == '.' && p[1] == '.' &&
            (p[2] == '/' || p[2] == '\0') &&
            (p == path || p[-1] == '/')) {
            return 1;
        }
        p++;
    }
    return 0;
}

/* VFS 路径 -> 物理路径：<root>/<path>；成功返回 0 */
static int phys_path(const char *path, char *out, uint32_t cap)
{
    uint32_t n;
    uint32_t len;

    if (path == NULL || out == NULL || cap == 0U) {
        return -1;
    }
    if (path_unsafe(path) != 0) {
        return -1;
    }
    while (*path == '/') {
        path++;
    }

    n = (uint32_t)strlen(s_fs.root);
    if (n + 1U >= cap) {
        return -1;
    }
    memcpy(out, s_fs.root, n);
    out[n] = '/';
    n++;

    len = (uint32_t)strlen(path);
    if (n + len >= cap) {
        return -1;
    }
    memcpy(&out[n], path, len + 1U);
    return 0;
}

/* 取文件名（不含目录） */
static const char *path_base(const char *path)
{
    const char *p = strrchr(path, '/');

    return (p != NULL) ? (p + 1) : path;
}

/* ============================== 文件操作 ============================== */

static int dir_op_format(void *ctx)
{
    (void)ctx;
    return FS_ERR_NOTSUP;               /* 目录后端无格式化概念 */
}

static int dir_op_mount(void *ctx)
{
    (void)ctx;
    return FS_OK;
}

static int dir_op_unmount(void *ctx)
{
    (void)ctx;
    return FS_OK;
}

/* 宿主目录不做块统计：给出"未知"的容量信息 */
static int dir_op_statfs(void *ctx, fs_statfs_t *out)
{
    (void)ctx;
    if (out == NULL) {
        return FS_ERR_INVAL;
    }
    memset(out, 0, sizeof(*out));
    out->block_size = 512U;
    return FS_OK;
}

static int dir_op_open(void *ctx, const char *path, uint32_t flags, void **fp)
{
    char phys[APP_FS_PATH_MAX];
    const char *mode;
    FILE *f;

    (void)ctx;
    if (path == NULL || fp == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }

    /* O_CREAT|O_EXCL：已存在则失败 */
    if ((flags & FS_O_CREAT) != 0U && (flags & FS_O_EXCL) != 0U) {
        struct stat st;

        if (stat(phys, &st) == 0) {
            return FS_ERR_EXIST;
        }
    }

    if ((flags & FS_O_APPEND) != 0U) {
        mode = "ab+";
    } else if ((flags & FS_O_CREAT) != 0U) {
        mode = ((flags & FS_O_TRUNC) != 0U) ? "wb+" : "rb+";
    } else if ((flags & FS_O_RDWR) == FS_O_RDWR) {
        mode = "rb+";
    } else if ((flags & FS_O_WRONLY) != 0U) {
        mode = "wb";
    } else {
        mode = "rb";
    }

    f = fopen(phys, mode);
    if (f == NULL && (flags & FS_O_CREAT) != 0U &&
        strcmp(mode, "rb+") == 0) {
        f = fopen(phys, "wb+");           /* 文件不存在：按创建处理 */
    }
    if (f == NULL) {
        return (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_IO;
    }
    *fp = f;
    return FS_OK;
}

static int dir_op_close(void *ctx, void *fp)
{
    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    return (fclose((FILE *)fp) == 0) ? FS_OK : FS_ERR_IO;
}

static int32_t dir_op_read(void *ctx, void *fp, void *buf, uint32_t size)
{
    size_t n;

    (void)ctx;
    if (fp == NULL || buf == NULL) {
        return FS_ERR_BADF;
    }
    n = fread(buf, 1U, size, (FILE *)fp);
    return (int32_t)n;                   /* 0 表示读到文件尾 */
}

static int32_t dir_op_write(void *ctx, void *fp, const void *buf, uint32_t size)
{
    size_t n;

    (void)ctx;
    if (fp == NULL || buf == NULL) {
        return FS_ERR_BADF;
    }
    n = fwrite(buf, 1U, size, (FILE *)fp);
    fflush((FILE *)fp);
    return (int32_t)n;
}

static int dir_op_seek(void *ctx, void *fp, int32_t offset, int whence)
{
    int w;

    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    w = (whence == 1) ? SEEK_CUR : ((whence == 2) ? SEEK_END : SEEK_SET);
    return (fseek((FILE *)fp, (long)offset, w) == 0) ? FS_OK : FS_ERR_IO;
}

static int32_t dir_op_tell(void *ctx, void *fp)
{
    long pos;

    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    pos = ftell((FILE *)fp);
    return (int32_t)pos;
}

static uint32_t dir_op_size(void *ctx, void *fp)
{
    FILE *f;
    long cur;
    long end;

    (void)ctx;
    if (fp == NULL) {
        return 0U;
    }
    f = (FILE *)fp;
    cur = ftell(f);
    if (cur < 0L || fseek(f, 0L, SEEK_END) != 0) {
        return 0U;
    }
    end = ftell(f);
    (void)fseek(f, cur, SEEK_SET);
    return (end > 0L) ? (uint32_t)end : 0U;
}

/* ============================== 属性与目录 ============================== */

static int dir_op_stat(void *ctx, const char *path, fs_stat_t *out)
{
    char phys[APP_FS_PATH_MAX];
    struct stat st;

    (void)ctx;
    if (path == NULL || out == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
    if (stat(phys, &st) != 0) {
        return (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_IO;
    }
    memset(out, 0, sizeof(*out));
    out->type = ((st.st_mode & S_IFDIR) != 0) ? FS_TYPE_DIR : FS_TYPE_FILE;
    out->size = (uint32_t)st.st_size;
    strncpy(out->name, path_base(phys), FS_NAME_MAX);
    out->name[FS_NAME_MAX] = '\0';
    return FS_OK;
}

static int dir_op_mkdir(void *ctx, const char *path)
{
    char phys[APP_FS_PATH_MAX];
    int rc;

    (void)ctx;
    if (path == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
#ifdef _WIN32
    rc = _mkdir(phys);
#else
    rc = mkdir(phys, 0775);
#endif
    if (rc != 0) {
        return (errno == EEXIST) ? FS_ERR_EXIST : FS_ERR_IO;
    }
    return FS_OK;
}

static int dir_op_rmdir(void *ctx, const char *path)
{
    char phys[APP_FS_PATH_MAX];
    int rc;

    (void)ctx;
    if (path == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
#ifdef _WIN32
    rc = _rmdir(phys);
#else
    rc = rmdir(phys);
#endif
    if (rc != 0) {
        return (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_IO;
    }
    return FS_OK;
}

static int dir_op_unlink(void *ctx, const char *path)
{
    char phys[APP_FS_PATH_MAX];

    (void)ctx;
    if (path == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
    if (remove(phys) != 0) {
        return (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_IO;
    }
    return FS_OK;
}

static int dir_op_rename(void *ctx, const char *oldpath, const char *newpath)
{
    char phys_old[APP_FS_PATH_MAX];
    char phys_new[APP_FS_PATH_MAX];

    (void)ctx;
    if (oldpath == NULL || newpath == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(oldpath, phys_old, sizeof(phys_old)) != 0 ||
        phys_path(newpath, phys_new, sizeof(phys_new)) != 0) {
        return FS_ERR_INVAL;
    }
    if (rename(phys_old, phys_new) != 0) {
        return (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_IO;
    }
    return FS_OK;
}

static int dir_op_opendir(void *ctx, const char *path, void **dp)
{
    char phys[APP_FS_PATH_MAX];
    app_dir_t *d;

    (void)ctx;
    if (path == NULL || dp == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
    d = (app_dir_t *)calloc(1U, sizeof(*d));
    if (d == NULL) {
        return FS_ERR_NOMEM;
    }
    d->dir = opendir(phys);
    if (d->dir == NULL) {
        int err = (errno == ENOENT) ? FS_ERR_NOENT : FS_ERR_NOTDIR;

        free(d);
        return err;
    }
    strncpy(d->path, phys, sizeof(d->path) - 1U);
    d->path[sizeof(d->path) - 1U] = '\0';
    *dp = d;
    return FS_OK;
}

static int dir_op_readdir(void *ctx, void *dp, fs_dirent_t *entry)
{
    app_dir_t *d = (app_dir_t *)dp;
    struct dirent *e;

    (void)ctx;
    if (d == NULL || d->dir == NULL || entry == NULL) {
        return FS_ERR_INVAL;
    }
    for (;;) {
        char full[APP_FS_PATH_MAX];
        struct stat st;

        e = readdir(d->dir);
        if (e == NULL) {
            return 1;                     /* 遍历结束 */
        }
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }
        memset(entry, 0, sizeof(*entry));
        entry->type = FS_TYPE_FILE;
        if (snprintf(full, sizeof(full), "%s/%s", d->path, e->d_name) <
            (int)sizeof(full)) {
            if (stat(full, &st) == 0) {
                entry->type = ((st.st_mode & S_IFDIR) != 0) ? FS_TYPE_DIR
                                                            : FS_TYPE_FILE;
                entry->size = (uint32_t)st.st_size;
            }
        }
        strncpy(entry->name, e->d_name, FS_NAME_MAX);
        entry->name[FS_NAME_MAX] = '\0';
        return 0;
    }
}

static int dir_op_closedir(void *ctx, void *dp)
{
    app_dir_t *d = (app_dir_t *)dp;

    (void)ctx;
    if (d == NULL) {
        return FS_ERR_BADF;
    }
    if (d->dir != NULL) {
        (void)closedir(d->dir);
        d->dir = NULL;
    }
    free(d);
    return FS_OK;
}

static const fs_ops_t s_dir_ops = {
    .format = dir_op_format,
    .mount = dir_op_mount,
    .unmount = dir_op_unmount,
    .statfs = dir_op_statfs,
    .open = dir_op_open,
    .close = dir_op_close,
    .read = dir_op_read,
    .write = dir_op_write,
    .seek = dir_op_seek,
    .tell = dir_op_tell,
    .size = dir_op_size,
    .stat = dir_op_stat,
    .mkdir = dir_op_mkdir,
    .rmdir = dir_op_rmdir,
    .unlink = dir_op_unlink,
    .rename = dir_op_rename,
    .opendir = dir_op_opendir,
    .readdir = dir_op_readdir,
    .closedir = dir_op_closedir
};

/* ============================== 挂载 / 卸载 ============================== */

int app_fs_init(const char *root)
{
    uint32_t len;

    if (s_fs.mounted != 0U) {
        return 0;                         /* 已挂载 */
    }
    if (root == NULL || root[0] == '\0') {
        root = APP_FS_ROOT_DIR;
    }
    strncpy(s_fs.root, root, sizeof(s_fs.root) - 1U);
    s_fs.root[sizeof(s_fs.root) - 1U] = '\0';

    /* 去掉末尾多余的 '/'（根目录 "/" 除外） */
    len = (uint32_t)strlen(s_fs.root);
    while (len > 1U && s_fs.root[len - 1U] == '/') {
        s_fs.root[len - 1U] = '\0';
        len--;
    }

    if (vfs_mount("/", &s_dir_ops, &s_fs) != FS_OK) {
        ros_printf("fs: mount '%s' failed\n", s_fs.root);
        return -1;
    }
    ros_printf("fs: %s mounted (host dir)\n", s_fs.root);
    s_fs.mounted = 1U;
    return 0;
}

void app_fs_deinit(void)
{
    if (s_fs.mounted == 0U) {
        return;
    }
    (void)vfs_umount("/");
    s_fs.mounted = 0U;
}

int app_fs_ready(void)
{
    return (s_fs.mounted != 0U) ? 0 : -1;
}

const char *app_fs_root(void)
{
    return s_fs.root;
}
