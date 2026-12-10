/*
 * fs_pc.c - PC 平台的宿主目录文件系统后端
 *
 * 直接使用宿主机的目录/文件实现 fs_ops_t，并挂载到 VFS 根 "/"：
 *   - 不支持 format（目录后端没有"格式化"概念）；
 *   - 拒绝带 ".." 的路径，避免越出挂载根目录；
 *   - statfs 只给出粗略信息（宿主目录不做块统计）。
 */

#include "fs_pc.h"
#include "common.h"

#if defined(ROS_PLATFORM_PC)

#include "fs.h"
#include "ros.h"
#include "libc/libc.h"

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
#define FS_PC_PATH_MAX   512U

static struct {
    char     mount[FS_MOUNT_MAX];    /* VFS 挂载点 */
    char     root[FS_PC_PATH_MAX];   /* 物理根目录 */
    uint8_t  mounted;
} s_pc;

/* 目录句柄：DIR* + 目录物理路径（用于给条目 stat） */
typedef struct {
    DIR *dir;
    char path[FS_PC_PATH_MAX];
} fs_pc_dir_t;

/* ============================== 路径处理 ============================== */

/*
 * path_unsafe - 检查路径中是否含 ".." 组件
 * 返回: 1 含越界风险，0 安全。
 * 注意: 仅匹配独立组件 ".."（前后为 '/' 或结尾），用于防止越出挂载根目录。
 */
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

/*
 * phys_path - VFS 路径转换为宿主物理路径（<root>/<path>）
 * 参数 @path: VFS 相对路径（可带前导 '/'）
 *      @out:  输出缓冲区
 *      @cap:  缓冲区容量
 * 返回: 0 成功，-1 失败（参数非法/含 ".."/缓冲区不足）
 * 注意: 会跳过前导 '/'，但仍要求最终结果以 s_pc.root 为前缀。
 */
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

    n = (uint32_t)strlen(s_pc.root);
    if (n + 1U >= cap) {
        return -1;
    }
    memcpy(out, s_pc.root, n);
    out[n] = '/';
    n++;

    len = (uint32_t)strlen(path);
    if (n + len >= cap) {
        return -1;
    }
    memcpy(&out[n], path, len + 1U);
    return 0;
}

/*
 * path_base - 取路径最后一段文件名
 * 返回: 指向输入字符串内部的指针；无 '/' 时返回原字符串。调用者不得释放。
 */
/* 取文件名（不含目录） */
static const char *path_base(const char *path)
{
    const char *p = strrchr(path, '/');

    return (p != NULL) ? (p + 1) : path;
}

/* ============================== 文件操作 ============================== */

/*
 * pc_op_format - format 回调：宿主目录后端不支持格式化
 * 返回: 恒为 FS_ERR_NOTSUP。
 */
static int pc_op_format(void *ctx)
{
    (void)ctx;
    return FS_ERR_NOTSUP;               /* 目录后端无格式化概念 */
}

/*
 * pc_op_mount - mount 回调：宿主目录无需额外动作
 * 返回: FS_OK。
 */
static int pc_op_mount(void *ctx)
{
    (void)ctx;
    return FS_OK;
}

/*
 * pc_op_unmount - unmount 回调：宿主目录无需额外动作
 * 返回: FS_OK。
 */
static int pc_op_unmount(void *ctx)
{
    (void)ctx;
    return FS_OK;
}

/*
 * pc_op_statfs - statfs 回调：返回粗略容量信息
 * 参数 @out: 输出结构，不能为 NULL
 * 返回: FS_OK / FS_ERR_INVAL
 * 注意: 宿主目录不做块统计，total/free 均置 0，仅给出 block_size=512。
 */
/* 宿主目录不做块统计：给出"未知"的容量信息 */
static int pc_op_statfs(void *ctx, fs_statfs_t *out)
{
    (void)ctx;
    if (out == NULL) {
        return FS_ERR_INVAL;
    }
    memset(out, 0, sizeof(*out));
    out->block_size = 512U;
    return FS_OK;
}

/*
 * pc_op_open - open 回调：用宿主 fopen 打开/创建文件
 * 参数 @flags: FS_O_* 组合，映射为 fopen 模式（"rb"/"wb"/"rb+"/"ab+" 等）
 *      @fp:    输出 FILE* 指针
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_EXIST / FS_ERR_NOENT / FS_ERR_IO
 * 注意: O_CREAT|O_EXCL 先 stat 判存在；"rb+" 打开失败且带 O_CREAT 时回退 "wb+"，
 *       以模拟“不存在则创建”的语义。
 */
static int pc_op_open(void *ctx, const char *path, uint32_t flags, void **fp)
{
    char phys[FS_PC_PATH_MAX];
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

/*
 * pc_op_close - close 回调：关闭 FILE*
 * 返回: FS_OK / FS_ERR_BADF / FS_ERR_IO（fclose 失败）
 */
static int pc_op_close(void *ctx, void *fp)
{
    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    return (fclose((FILE *)fp) == 0) ? FS_OK : FS_ERR_IO;
}

/*
 * pc_op_read - read 回调：从 FILE* 读取
 * 返回: 实际读取字节数（0 表示 EOF）或 FS_ERR_BADF。
 */
static int32_t pc_op_read(void *ctx, void *fp, void *buf, uint32_t size)
{
    size_t n;

    (void)ctx;
    if (fp == NULL || buf == NULL) {
        return FS_ERR_BADF;
    }
    n = fread(buf, 1U, size, (FILE *)fp);
    return (int32_t)n;                   /* 0 表示读到文件尾 */
}

/*
 * pc_op_write - write 回调：写入 FILE* 并立即 fflush
 * 返回: 实际写入字节数或 FS_ERR_BADF。
 * 注意: 每次写后刷写，降低掉电丢数据风险，但会牺牲吞吐。
 */
static int32_t pc_op_write(void *ctx, void *fp, const void *buf, uint32_t size)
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

/*
 * pc_op_seek - seek 回调：fseek 定位
 * 参数 @whence: 1=CUR，2=END，其它按 SET 处理
 * 返回: FS_OK / FS_ERR_BADF / FS_ERR_IO
 */
static int pc_op_seek(void *ctx, void *fp, int32_t offset, int whence)
{
    int w;

    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    w = (whence == 1) ? SEEK_CUR : ((whence == 2) ? SEEK_END : SEEK_SET);
    return (fseek((FILE *)fp, (long)offset, w) == 0) ? FS_OK : FS_ERR_IO;
}

/*
 * pc_op_tell - tell 回调：读取 FILE* 当前偏移
 * 返回: 当前偏移或 FS_ERR_BADF。
 */
static int32_t pc_op_tell(void *ctx, void *fp)
{
    long pos;

    (void)ctx;
    if (fp == NULL) {
        return FS_ERR_BADF;
    }
    pos = ftell((FILE *)fp);
    return (int32_t)pos;
}

/*
 * pc_op_size - size 回调：通过 seek 到末尾测量文件大小
 * 返回: 文件字节数；失败或句柄为空返回 0。
 * 注意: 测量后会恢复原偏移，但若恢复失败不影响返回值。
 */
static uint32_t pc_op_size(void *ctx, void *fp)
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

/*
 * pc_op_stat - stat 回调：查询宿主文件元信息
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_IO
 * 注意: name 取物理路径的最后一段；目录/文件类型由 st_mode 判断。
 */
static int pc_op_stat(void *ctx, const char *path, fs_stat_t *out)
{
    char phys[FS_PC_PATH_MAX];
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
    (void)snprintf(out->name, sizeof(out->name), "%s", path_base(phys));
    return FS_OK;
}

/*
 * pc_op_mkdir - mkdir 回调：创建宿主目录
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_EXIST / FS_ERR_IO
 * 注意: Windows 用 _mkdir，POSIX 用 mkdir(0775)。
 */
static int pc_op_mkdir(void *ctx, const char *path)
{
    char phys[FS_PC_PATH_MAX];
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

/*
 * pc_op_rmdir - rmdir 回调：删除宿主目录
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_IO
 */
static int pc_op_rmdir(void *ctx, const char *path)
{
    char phys[FS_PC_PATH_MAX];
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

/*
 * pc_op_unlink - unlink 回调：删除宿主文件
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_IO
 */
static int pc_op_unlink(void *ctx, const char *path)
{
    char phys[FS_PC_PATH_MAX];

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

/*
 * pc_op_rename - rename 回调：重命名宿主文件/目录
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_IO
 * 注意: 两个路径都要经过 phys_path 校验，防止越界。
 */
static int pc_op_rename(void *ctx, const char *oldpath, const char *newpath)
{
    char phys_old[FS_PC_PATH_MAX];
    char phys_new[FS_PC_PATH_MAX];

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

/*
 * pc_op_opendir - opendir 回调：打开宿主目录
 * 参数 @dp: 输出动态分配的 fs_pc_dir_t
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOMEM / FS_ERR_NOENT / FS_ERR_NOTDIR
 * 内存: fs_pc_dir_t 由 calloc 分配，由 pc_op_closedir 释放；保存物理路径用于
 *       后续给目录项 stat。
 */
static int pc_op_opendir(void *ctx, const char *path, void **dp)
{
    char phys[FS_PC_PATH_MAX];
    fs_pc_dir_t *d;

    (void)ctx;
    if (path == NULL || dp == NULL) {
        return FS_ERR_INVAL;
    }
    if (phys_path(path, phys, sizeof(phys)) != 0) {
        return FS_ERR_INVAL;
    }
    d = (fs_pc_dir_t *)calloc(1U, sizeof(*d));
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

/*
 * pc_op_readdir - readdir 回调：读取下一个目录项
 * 返回: 0 有效条目；1 遍历结束；FS_ERR_INVAL 参数非法。
 * 注意: 跳过 "." 与 ".."；对每个条目 stat 以获得类型和大小；snprintf 越界时
 *       保守保留 FS_TYPE_FILE 且 size=0。
 */
static int pc_op_readdir(void *ctx, void *dp, fs_dirent_t *entry)
{
    fs_pc_dir_t *d = (fs_pc_dir_t *)dp;
    struct dirent *e;

    (void)ctx;
    if (d == NULL || d->dir == NULL || entry == NULL) {
        return FS_ERR_INVAL;
    }
    for (;;) {
        char full[FS_PC_PATH_MAX];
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
        (void)snprintf(entry->name, sizeof(entry->name), "%s", e->d_name);
        return 0;
    }
}

/*
 * pc_op_closedir - closedir 回调：关闭并释放目录句柄
 * 返回: FS_OK / FS_ERR_BADF
 */
static int pc_op_closedir(void *ctx, void *dp)
{
    fs_pc_dir_t *d = (fs_pc_dir_t *)dp;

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

static const fs_ops_t s_pc_ops = {
    .format = pc_op_format,
    .mount = pc_op_mount,
    .unmount = pc_op_unmount,
    .statfs = pc_op_statfs,
    .open = pc_op_open,
    .close = pc_op_close,
    .read = pc_op_read,
    .write = pc_op_write,
    .seek = pc_op_seek,
    .tell = pc_op_tell,
    .size = pc_op_size,
    .stat = pc_op_stat,
    .mkdir = pc_op_mkdir,
    .rmdir = pc_op_rmdir,
    .unlink = pc_op_unlink,
    .rename = pc_op_rename,
    .opendir = pc_op_opendir,
    .readdir = pc_op_readdir,
    .closedir = pc_op_closedir
};

/* ============================== 挂载 / 卸载 ============================== */

/*
 * fs_pc_init - 把宿主目录挂载到 VFS
 * 参数 @cfg: 可选配置；mount/root 为空时使用 FS_PC_MOUNT / FS_PC_ROOT_DIR
 * 返回: 0 成功，-1 失败（长度非法或 fs_mount 失败）
 * 注意: 幂等；会去掉 root 末尾多余的 '/'（根 "/" 除外）。
 */
int fs_pc_init(const fs_pc_cfg_t *cfg)
{
    const char *mount;
    const char *root;
    uint32_t len;

    if (s_pc.mounted != 0U) {
        return 0;                         /* 已挂载 */
    }
    mount = (cfg != NULL && cfg->mount != NULL && cfg->mount[0] != '\0')
                ? cfg->mount : FS_PC_MOUNT;
    root = (cfg != NULL && cfg->root != NULL && cfg->root[0] != '\0')
               ? cfg->root : FS_PC_ROOT_DIR;

    len = (uint32_t)strlen(mount);
    if (len == 0U || len >= sizeof(s_pc.mount)) {
        return -1;
    }
    memcpy(s_pc.mount, mount, len + 1U);

    len = (uint32_t)strlen(root);
    if (len >= sizeof(s_pc.root)) {
        return -1;
    }
    memcpy(s_pc.root, root, len + 1U);

    /* 去掉末尾多余的 '/'（根目录 "/" 除外） */
    len = (uint32_t)strlen(s_pc.root);
    while (len > 1U && s_pc.root[len - 1U] == '/') {
        s_pc.root[len - 1U] = '\0';
        len--;
    }

    if (fs_mount(s_pc.mount, &s_pc_ops, &s_pc) != FS_OK) {
        printf("fs: mount '%s' -> '%s' failed\n", s_pc.mount, s_pc.root);
        return -1;
    }
    printf("fs: %s -> %s mounted (host dir)\n", s_pc.mount, s_pc.root);
    s_pc.mounted = 1U;
    return 0;
}

/*
 * fs_pc_deinit - 卸载 PC 目录后端
 * 说明: 未挂载时直接返回；忽略 fs_umount 的返回值。
 */
void fs_pc_deinit(void)
{
    if (s_pc.mounted == 0U) {
        return;
    }
    (void)fs_umount(s_pc.mount);
    s_pc.mounted = 0U;
}

/*
 * fs_pc_ready - 查询 PC 目录后端是否已挂载
 * 返回: 0 已挂载，-1 未挂载。
 */
int fs_pc_ready(void)
{
    return (s_pc.mounted != 0U) ? 0 : -1;
}

/*
 * fs_pc_root - 获取物理根目录路径
 * 返回: 指向静态 s_pc.root 的指针，调用者不得修改或释放。
 */
const char *fs_pc_root(void)
{
    return s_pc.root;
}

#endif /* ROS_PLATFORM_PC */
