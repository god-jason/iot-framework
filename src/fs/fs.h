#ifndef FS_H
#define FS_H

/*
 * fs.h - 通用文件系统接口（FSAL + 虚拟文件系统）
 * ============================================================================
 *
 * 本文件定义与具体文件系统无关的：
 *   - 错误码、打开标志、Seek 基准；
 *   - 文件/目录/空间统计数据结构；
 *   - 文件系统后端操作表 fs_ops_t；
 *   - 虚拟文件系统（VFS）：挂载表与路径前缀分发。
 *
 * 后端（littlefs / MFS / 目录等）实现 fs_ops_t，由 fs_mount() 挂载到
 * 某个路径前缀；上层应用统一通过 fs_* 接口访问，不直接依赖具体文件系统。
 */

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 单个文件名最大长度（不含 '\0'），需与后端 name_max 一致 */
#ifndef FS_NAME_MAX
#define FS_NAME_MAX      63
#endif

/* 完整路径最大长度，VFS 内部按此分配栈缓冲 */
#ifndef FS_PATH_MAX
#define FS_PATH_MAX      127
#endif

/* 打开标志：数值与 littlefs 保持一致，后端可直接透传 */
#define FS_O_RDONLY      0x0001   /* 只读 */
#define FS_O_WRONLY      0x0002   /* 只写 */
#define FS_O_RDWR        0x0003   /* 读写 */
#define FS_O_CREAT       0x0100   /* 不存在则创建 */
#define FS_O_EXCL        0x0200   /* 与 CREAT 同用，已存在则失败 */
#define FS_O_TRUNC       0x0400   /* 打开时清空 */
#define FS_O_APPEND      0x0800   /* 每次写前定位到文件尾 */

/* Seek 基准：数值与 littlefs 保持一致 */
#define FS_SEEK_SET      0
#define FS_SEEK_CUR      1
#define FS_SEEK_END      2

/* 文件类型 */
#define FS_TYPE_FILE     0x01
#define FS_TYPE_DIR      0x02

/*
 * 错误码。
 * 常见错误与 littlefs 数值一致，便于后端直接透传；
 * FS_ERR_FORMAT/STATE/BUSY 为本层补充。
 */
typedef enum {
    FS_OK               = 0,

    FS_ERR_IO           = -5,
    FS_ERR_NOENT        = -2,
    FS_ERR_EXIST        = -17,
    FS_ERR_NOTDIR       = -20,
    FS_ERR_ISDIR        = -21,
    FS_ERR_NOTEMPTY     = -39,
    FS_ERR_BADF         = -9,
    FS_ERR_FBIG         = -27,
    FS_ERR_INVAL        = -22,
    FS_ERR_NOSPC        = -28,
    FS_ERR_NOMEM        = -12,
    FS_ERR_NOATTR       = -61,
    FS_ERR_NAMETOOLONG  = -36,
    FS_ERR_CORRUPT      = -84,

    FS_ERR_NOTSUP       = -100,
    FS_ERR_FORMAT       = -101,
    FS_ERR_STATE        = -102,
    FS_ERR_BUSY         = -103,

    /* 与 MFS_ERR_* 数值保持一致的后端扩展错误 */
    FS_ERR_PARAM        = -1,
    FS_ERR_CRC          = -3,
    FS_ERR_VERSION      = -108,
    FS_ERR_READONLY     = -104,
    FS_ERR_TIMEOUT      = -105,
    FS_ERR_POWERLOSS    = -106,
    FS_ERR_BADBLOCK     = -107
} fs_error_t;

/*
 * 块设备接口。
 * 所有地址均为分区的绝对字节地址；erase 的 addr/size 必须按擦除块对齐。
 */
typedef struct {
    int (*read)(void *ctx, uint32_t addr, void *buf, uint32_t size);
    int (*program)(void *ctx, uint32_t addr, const void *buf, uint32_t size);
    int (*erase)(void *ctx, uint32_t addr, uint32_t size);
    int (*sync)(void *ctx);
    void *ctx;
} fs_blkdev_t;

/* 空间统计；used_blocks 由后端按已分配块估算 */
typedef struct {
    uint32_t total_bytes;
    uint32_t used_bytes;
    uint32_t free_bytes;
    uint32_t total_blocks;
    uint32_t used_blocks;
    uint32_t block_size;
} fs_statfs_t;

/* 文件/目录属性 */
typedef struct {
    uint8_t type;                 /* FS_TYPE_FILE / FS_TYPE_DIR */
    uint32_t size;                /* 目录为 0 */
    char name[FS_NAME_MAX + 1];   /* '\0' 结尾 */
} fs_stat_t;

/* 目录项（readdir 返回） */
typedef struct {
    uint8_t type;
    uint32_t size;
    char name[FS_NAME_MAX + 1];
} fs_dirent_t;

/*
 * 文件系统后端操作表。
 * ctx   ：后端实例指针；
 * fp/dp ：后端返回的句柄，VFS 原样保存，不可解释。
 *
 * open 成功时后端把句柄写入 *fp；readdir 返回 0=有项、1=结束、负值=错误。
 */
typedef struct fs_ops {
    int (*format)(void *ctx);
    int (*mount)(void *ctx);
    int (*unmount)(void *ctx);
    int (*statfs)(void *ctx, fs_statfs_t *stat);

    int (*open)(void *ctx, const char *path, uint32_t flags, void **fp);
    int (*close)(void *ctx, void *fp);
    int32_t (*read)(void *ctx, void *fp, void *buf, uint32_t size);
    int32_t (*write)(void *ctx, void *fp, const void *buf, uint32_t size);
    int (*seek)(void *ctx, void *fp, int32_t offset, int whence);
    int32_t (*tell)(void *ctx, void *fp);
    uint32_t (*size)(void *ctx, void *fp);

    int (*stat)(void *ctx, const char *path, fs_stat_t *stat);
    int (*mkdir)(void *ctx, const char *path);
    int (*rmdir)(void *ctx, const char *path);
    int (*unlink)(void *ctx, const char *path);
    int (*rename)(void *ctx, const char *oldpath, const char *newpath);

    int (*opendir)(void *ctx, const char *path, void **dp);
    int (*readdir)(void *ctx, void *dp, fs_dirent_t *entry);
    int (*closedir)(void *ctx, void *dp);
} fs_ops_t;

/* 错误码转可读字符串 */
const char *fs_strerror(int error);

/* ================= 虚拟文件系统（VFS）：挂载与路径分发 ================= */

/*
 * 路径规则：
 *   - 挂载点必须以 '/' 开头，根挂载点为 "/"；
 *   - 访问路径在挂载点之后的部分（去掉挂载前缀）传给后端；
 *   - 例如挂载点 "/logs"，访问 "/logs/a.txt" 时后端收到 "/a.txt"。
 *
 * 句柄使用约定：
 *   - fs_file_t / fs_dir_t 由调用者分配，使用前必须 memset 为 0；
 *   - fs_format 要求该挂载点没有打开的文件/目录句柄。
 */

#ifndef FS_MAX_MOUNTS
#define FS_MAX_MOUNTS       8
#endif

#ifndef FS_MOUNT_MAX
#define FS_MOUNT_MAX        32
#endif

struct fs_mount;

/* 文件句柄：由调用者分配，open 成功后 used=1 */
typedef struct {
    struct fs_mount *mnt;
    void *fp;
    uint32_t flags;
    uint8_t used;
} fs_file_t;

/* 目录句柄：由调用者分配 */
typedef struct {
    struct fs_mount *mnt;
    void *dp;
    uint8_t used;
} fs_dir_t;

/* 挂载/卸载/格式化；mp 为挂载点（"/" 或 "/xxx"） */
int fs_mount(const char *mp, const fs_ops_t *ops, void *ctx);
int fs_umount(const char *mp);
int fs_format(const char *mp);

/* 空间统计；path 可为挂载点或其下任意路径 */
int fs_statfs(const char *path, fs_statfs_t *stat);

/* 文件操作 */
int fs_open(const char *path, uint32_t flags, fs_file_t *file);
int fs_close(fs_file_t *file);
int32_t fs_read(fs_file_t *file, void *buf, uint32_t size);
int32_t fs_write(fs_file_t *file, const void *buf, uint32_t size);
int fs_seek(fs_file_t *file, int32_t offset, int whence);
int32_t fs_tell(fs_file_t *file);
uint32_t fs_size(fs_file_t *file);

/* 命名空间操作 */
int fs_stat(const char *path, fs_stat_t *stat);
int fs_exists(const char *path);        /* 1=存在，0=不存在，负值=错误 */
int fs_isdir(const char *path);         /* 1=目录，0=非目录，负值=错误 */
int fs_mkdir(const char *path);
int fs_rmdir(const char *path);
int fs_unlink(const char *path);
int fs_rename(const char *oldpath, const char *newpath);

/* 目录遍历：0=有项，1=结束，负值=错误 */
int fs_opendir(const char *path, fs_dir_t *dir);
int fs_readdir(fs_dir_t *dir, fs_dirent_t *entry);
int fs_closedir(fs_dir_t *dir);

#ifdef __cplusplus
}
#endif

#endif /* FS_H */
