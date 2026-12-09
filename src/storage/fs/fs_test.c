/*
 * fs_test.c - VFS + MFS 适配层测试
 * ============================================================================
 *
 * 两块 64KB RAM 盘（16 x 4KB，模拟 NOR 1->0 编程），
 * 分别把 MFS 挂载到 "/a" 与 "/b"，验证：
 *   - VFS 多挂载点前缀分发；
 *   - 文件/目录接口与 MFS 适配层；
 *   - 跨挂载点重命名拒绝；
 *   - 卸载/重挂载持久化。
 */

#include "test.h"
#include "ros.h"
#include "fs.h"
#include "mfs.h"
#include "fs.h"
#include "fs_cmd.h"
#include "roshell.h"
#include "roshell_repl.h"
#include "roshell_fs.h"

#include <string.h>

#define T_BLOCK_SIZE   4096u
#define T_BLOCK_COUNT  16u
#define T_DISK_SIZE    (T_BLOCK_SIZE * T_BLOCK_COUNT)

static uint8_t s_disk[T_DISK_SIZE];
static uint8_t s_disk_b[T_DISK_SIZE];



/* ---------------- RAM 块设备 ---------------- */

/*
 * disk_read - RAM 盘读操作（模拟块设备 read 回调）
 * 返回: 0 成功，-1 越界
 * 说明: ctx 指向对应的 RAM 盘缓冲区；检查 addr+size 不超过 T_DISK_SIZE。
 */
static int disk_read(void *ctx, uint32_t addr, void *buf, uint32_t size)
{
    const uint8_t *disk = (const uint8_t *)ctx;

    if (addr > T_DISK_SIZE || size > T_DISK_SIZE - addr) {
        return -1;
    }
    memcpy(buf, &disk[addr], size);
    return 0;
}

/*
 * disk_program - RAM 盘写操作（模拟 NOR 只能 1->0 的编程特性）
 * 返回: 0 成功，-1 越界
 * 说明: 用按位与模拟闪存编程，确保上层擦除逻辑会被实际检验。
 */
static int disk_program(void *ctx, uint32_t addr, const void *buf,
                        uint32_t size)
{
    uint8_t *disk = (uint8_t *)ctx;
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t i;

    if (addr > T_DISK_SIZE || size > T_DISK_SIZE - addr) {
        return -1;
    }
    for (i = 0u; i < size; i++) {
        disk[addr + i] &= src[i];
    }
    return 0;
}

/*
 * disk_erase - RAM 盘擦除（填充 0xFF）
 * 返回: 0 成功，-1 越界或未按块对齐
 * 说明: 强制 addr/size 均为 T_BLOCK_SIZE 的整数倍，检验 MFS 擦除对齐约束。
 */
static int disk_erase(void *ctx, uint32_t addr, uint32_t size)
{
    uint8_t *disk = (uint8_t *)ctx;

    if (addr > T_DISK_SIZE || size > T_DISK_SIZE - addr ||
        (addr % T_BLOCK_SIZE) != 0u || (size % T_BLOCK_SIZE) != 0u) {
        return -1;
    }
    memset(&disk[addr], 0xFFu, size);
    return 0;
}

/*
 * disk_sync - RAM 盘同步（无实际操作）
 * 返回: 恒为 0。
 */
static int disk_sync(void *ctx)
{
    (void)ctx;
    return 0;
}

/* ---------------- MFS 适配层（测试专用） ---------------- */

typedef struct {
    mfs_t fs;
    mfs_blockdev_t dev;
    mfs_config_t cfg;
    uint8_t workbuf[MFS_WORKBUF_SIZE];
    uint8_t mounted;
    uint8_t auto_format;
} test_mfs_t;

/*
 * map_err - 把 MFS 错误码映射为 VFS 错误码
 * 返回: 对应的 FS_ERR_*；未知错误统一映射为 FS_ERR_IO。
 * 说明: 测试适配层用显式映射验证错误码语义与真实后端一致。
 */
static int map_err(int err)
{
    switch (err) {
    case MFS_OK:               return FS_OK;
    case MFS_ERR_PARAM:        return FS_ERR_INVAL;
    case MFS_ERR_IO:           return FS_ERR_IO;
    case MFS_ERR_CRC:          return FS_ERR_CORRUPT;
    case MFS_ERR_FORMAT:       return FS_ERR_FORMAT;
    case MFS_ERR_VERSION:      return FS_ERR_NOTSUP;
    case MFS_ERR_NOENT:        return FS_ERR_NOENT;
    case MFS_ERR_EXIST:        return FS_ERR_EXIST;
    case MFS_ERR_NOTDIR:       return FS_ERR_NOTDIR;
    case MFS_ERR_ISDIR:        return FS_ERR_ISDIR;
    case MFS_ERR_NOSPC:        return FS_ERR_NOSPC;
    case MFS_ERR_NOMEM:        return FS_ERR_NOMEM;
    case MFS_ERR_BUSY:         return FS_ERR_BUSY;
    case MFS_ERR_INVAL:        return FS_ERR_INVAL;
    case MFS_ERR_NOTEMPTY:     return FS_ERR_NOTEMPTY;
    case MFS_ERR_BADF:         return FS_ERR_BADF;
    case MFS_ERR_NOTSUP:       return FS_ERR_NOTSUP;
    case MFS_ERR_STATE:        return FS_ERR_STATE;
    default:                   return FS_ERR_IO;
    }
}

/*
 * map_flags - 把 VFS 的 FS_O_* 标志转换为 MFS_O_* 标志
 * 返回: 转换后的 MFS 打开标志。
 * 说明: 低 2 位访问模式位直接保留，其余按位补齐创建/排他/截断/追加。
 */
static uint32_t map_flags(uint32_t flags)
{
    uint32_t out = flags & 3u;

    if ((flags & FS_O_CREAT) != 0u) {
        out |= MFS_O_CREAT;
    }
    if ((flags & FS_O_EXCL) != 0u) {
        out |= MFS_O_EXCL;
    }
    if ((flags & FS_O_TRUNC) != 0u) {
        out |= MFS_O_TRUNC;
    }
    if ((flags & FS_O_APPEND) != 0u) {
        out |= MFS_O_APPEND;
    }
    return out;
}

/*
 * map_io - 读写返回值转换：负值映射为 VFS 错误码，非负原样返回
 * 返回: 字节数或 FS_ERR_*。
 */
static int32_t map_io(int32_t n)
{
    return (n < 0) ? map_err(n) : n;
}

/*
 * op_format - 测试用 format 回调：格式化 MFS 并映射错误码
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_format(void *ctx)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    int err = mfs_format(&m->fs);

    if (err == MFS_OK) {
        m->mounted = 1u;
    }
    return map_err(err);
}

/*
 * op_mount - 测试用 mount 回调：挂载 MFS，失败时按 auto_format 自动格式化
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_mount(void *ctx)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    int err = mfs_mount(&m->fs);

    if (err != MFS_OK && m->auto_format != 0u) {
        err = mfs_format(&m->fs);
    }
    if (err == MFS_OK) {
        m->mounted = 1u;
    }
    return map_err(err);
}

/*
 * op_unmount - 测试用 unmount 回调：卸载 MFS 并清除 mounted
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_unmount(void *ctx)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    int err = mfs_unmount(&m->fs);

    m->mounted = 0u;
    return map_err(err);
}

/*
 * op_statfs - 测试用 statfs 回调：换算 MFS 容量统计
 * 返回: FS_OK / FS_ERR_INVAL / 映射后的 FS_ERR_*。
 * 说明: used_blocks 同样做“total - free - bad”的下溢保护。
 */
static int op_statfs(void *ctx, fs_statfs_t *stat)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    mfs_statfs_t st;
    int err;

    if (stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_statfs(&m->fs, &st);
    if (err != MFS_OK) {
        return map_err(err);
    }
    stat->total_bytes = st.total_bytes;
    stat->used_bytes = st.used_bytes;
    stat->free_bytes = st.free_bytes;
    stat->total_blocks = st.total_blocks;
    stat->used_blocks = (st.total_blocks >= st.free_blocks + st.bad_blocks)
                            ? st.total_blocks - st.free_blocks - st.bad_blocks
                            : 0u;
    stat->block_size = st.block_size;
    return FS_OK;
}

/*
 * op_open - 测试用 open 回调：转换 flags 后打开 MFS 文件
 * 返回: FS_OK / FS_ERR_INVAL / 映射后的 FS_ERR_*。
 */
static int op_open(void *ctx, const char *path, uint32_t flags, void **fp)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    mfs_file_t *file = NULL;
    int err;

    if (path == NULL || fp == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_open(&m->fs, path, map_flags(flags), &file);
    if (err != MFS_OK) {
        return map_err(err);
    }
    *fp = file;
    return FS_OK;
}

/*
 * op_close - 测试用 close 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_close(void *ctx, void *fp)
{
    (void)ctx;
    return map_err(mfs_close((mfs_file_t *)fp));
}

/*
 * op_read - 测试用 read 回调
 * 返回: 实际字节数或映射后的 FS_ERR_*。
 */
static int32_t op_read(void *ctx, void *fp, void *buf, uint32_t size)
{
    (void)ctx;
    return map_io((int32_t)mfs_read((mfs_file_t *)fp, buf, size));
}

/*
 * op_write - 测试用 write 回调
 * 返回: 实际字节数或映射后的 FS_ERR_*。
 */
static int32_t op_write(void *ctx, void *fp, const void *buf, uint32_t size)
{
    (void)ctx;
    return map_io((int32_t)mfs_write((mfs_file_t *)fp, buf, size));
}

/*
 * op_seek - 测试用 seek 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_seek(void *ctx, void *fp, int32_t offset, int whence)
{
    (void)ctx;
    return map_err(mfs_seek((mfs_file_t *)fp, offset, whence));
}

/*
 * op_tell - 测试用 tell 回调
 * 返回: 当前偏移。
 */
static int32_t op_tell(void *ctx, void *fp)
{
    (void)ctx;
    return (int32_t)mfs_tell((mfs_file_t *)fp);
}

/*
 * op_size - 测试用 size 回调
 * 返回: 文件字节数。
 */
static uint32_t op_size(void *ctx, void *fp)
{
    (void)ctx;
    return (uint32_t)mfs_size((mfs_file_t *)fp);
}

/*
 * op_stat - 测试用 stat 回调
 * 返回: FS_OK / FS_ERR_INVAL / 映射后的 FS_ERR_*。
 * 说明: 用 strncpy + 手动补 '\0' 拷贝名称，验证超长名称的截断行为。
 */
static int op_stat(void *ctx, const char *path, fs_stat_t *stat)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    mfs_stat_t st;
    int err;

    if (path == NULL || stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_stat(&m->fs, path, &st);
    if (err != MFS_OK) {
        return map_err(err);
    }
    stat->type = st.type;
    stat->size = st.size;
    strncpy(stat->name, st.name, FS_NAME_MAX);
    stat->name[FS_NAME_MAX] = '\0';
    return FS_OK;
}

/*
 * op_mkdir - 测试用 mkdir 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_mkdir(void *ctx, const char *path)
{
    test_mfs_t *m = (test_mfs_t *)ctx;

    return map_err(mfs_mkdir(&m->fs, path));
}

/*
 * op_rmdir - 测试用 rmdir 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_rmdir(void *ctx, const char *path)
{
    test_mfs_t *m = (test_mfs_t *)ctx;

    return map_err(mfs_rmdir(&m->fs, path));
}

/*
 * op_unlink - 测试用 unlink 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_unlink(void *ctx, const char *path)
{
    test_mfs_t *m = (test_mfs_t *)ctx;

    return map_err(mfs_unlink(&m->fs, path));
}

/*
 * op_rename - 测试用 rename 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_rename(void *ctx, const char *oldpath, const char *newpath)
{
    test_mfs_t *m = (test_mfs_t *)ctx;

    return map_err(mfs_rename(&m->fs, oldpath, newpath));
}

/*
 * op_opendir - 测试用 opendir 回调
 * 返回: FS_OK / FS_ERR_INVAL / 映射后的 FS_ERR_*。
 */
static int op_opendir(void *ctx, const char *path, void **dp)
{
    test_mfs_t *m = (test_mfs_t *)ctx;
    mfs_dir_t *dir = NULL;
    int err;

    if (path == NULL || dp == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_opendir(&m->fs, path, &dir);
    if (err != MFS_OK) {
        return map_err(err);
    }
    *dp = dir;
    return FS_OK;
}

/*
 * op_readdir - 测试用 readdir 回调
 * 返回: 0 有效条目；1 遍历结束；映射后的 FS_ERR_*。
 */
static int op_readdir(void *ctx, void *dp, fs_dirent_t *entry)
{
    (void)ctx;
    mfs_dirent_t ent;
    int err;

    if (entry == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_readdir((mfs_dir_t *)dp, &ent);
    if (err < 0) {
        return map_err(err);
    }
    if (err > 0) {
        return 1;
    }
    entry->type = ent.type;
    entry->size = ent.size;
    strncpy(entry->name, ent.name, FS_NAME_MAX);
    entry->name[FS_NAME_MAX] = '\0';
    return 0;
}

/*
 * op_closedir - 测试用 closedir 回调
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 */
static int op_closedir(void *ctx, void *dp)
{
    (void)ctx;
    return map_err(mfs_closedir((mfs_dir_t *)dp));
}

static const fs_ops_t s_test_ops = {
    .format = op_format,
    .mount = op_mount,
    .unmount = op_unmount,
    .statfs = op_statfs,
    .open = op_open,
    .close = op_close,
    .read = op_read,
    .write = op_write,
    .seek = op_seek,
    .tell = op_tell,
    .size = op_size,
    .stat = op_stat,
    .mkdir = op_mkdir,
    .rmdir = op_rmdir,
    .unlink = op_unlink,
    .rename = op_rename,
    .opendir = op_opendir,
    .readdir = op_readdir,
    .closedir = op_closedir
};

/*
 * test_mfs_setup - 初始化一个挂接指定 RAM 盘的测试 MFS 实例
 * 参数 @m:    待初始化的实例（内部清零）
 *      @disk: 关联的 RAM 盘缓冲区
 * 返回: FS_OK 或映射后的 FS_ERR_*。
 * 说明: 4 个块设备回调共享同一个 disk ctx；auto_format=1 使首次挂载可自动格式化。
 */
/* 初始化一个测试 MFS 实例（disks 为对应 RAM 盘） */
static int test_mfs_setup(test_mfs_t *m, uint8_t *disk)
{
    int err;

    memset(m, 0, sizeof(*m));
    m->auto_format = 1u;

    m->dev.read = disk_read;
    m->dev.program = disk_program;
    m->dev.erase = disk_erase;
    m->dev.sync = disk_sync;
    m->dev.ctx = disk;
    m->dev.start_addr = 0u;
    m->dev.total_size = T_DISK_SIZE;
    m->dev.erase_size = T_BLOCK_SIZE;
    m->dev.program_size = 1u;
    m->dev.read_size = 1u;

    m->cfg.workbuf = m->workbuf;
    m->cfg.workbuf_size = sizeof(m->workbuf);
    m->cfg.max_open_files = MFS_MAX_OPEN_FILES;
    m->cfg.max_open_dirs = MFS_MAX_OPEN_DIRS;
    m->cfg.auto_gc = 1u;

    err = mfs_init(&m->fs, &m->dev, &m->cfg);
    return map_err(err);
}

/*
 * read_all - 通过 VFS 读取整个文件到缓冲区
 * 参数 @path: 文件路径
 *      @buf:  输出缓冲区
 *      @cap:  缓冲区容量
 * 返回: 读取字节数，打开失败返回 FS_ERR_IO。
 * 说明: 单次 fs_read，依赖后端一次读满；仅用于小文件测试。
 */
/* 读取整个文件，返回字节数或负错误码 */
static int read_all(const char *path, void *buf, uint32_t cap)
{
    fs_file_t f;
    int32_t n;

    memset(&f, 0, sizeof(f));
    if (fs_open(path, FS_O_RDONLY, &f) != FS_OK) {
        return FS_ERR_IO;
    }
    n = fs_read(&f, buf, cap);
    (void)fs_close(&f);
    return (int)n;
}

/*
 * ut_fs - fs 组件回归测试入口
 * 覆盖场景与断言意图：
 *   - fs/vfs-mount：两个 RAM 盘分别挂到 "/a"、"/b"，验证重复挂载返回 EXIST、
 *     根路径识别为目录、目录创建与重复创建的 EXIST 语义。
 *   - fs/file-write-read：创建+读写文件，验证写 9 字节后 tell/size 均为 9，
 *     seek 回 0 后读回内容一致（检验偏移与数据落盘）。
 *   - fs/file-append：追加模式写入，验证文件内容拼接为 "hello mfs!"（10 字节）。
 *   - fs/rename-stat：重命名后旧路径不存在、新路径存在，stat 名称/类型/大小正确。
 *   - fs/readdir：目录遍历只返回 1 个条目且名称正确，结束标志为 1。
 *   - fs/statfs：总块数为 16 扇区去掉 2 个元数据块，块大小 4KB，已用块 > 0
 *     且空闲字节小于总字节（检验容量换算）。
 *   - fs/remount：卸载再挂载同一实例后数据仍可读（持久化）。
 *   - fs/vfs-multi-fs：在 "/b" 写入的数据不会出现在 "/a"，且跨挂载点 rename
 *     返回 NOTSUP。
 *   - fs/exec-file：把含 function/for/if 的脚本写入 MFS，交由 roshell 流式
 *     执行，断言变量结果（x=6/i=3/r=2）与文件不存在时返回 NOT_FOUND。
 *   - fs/errors-remove：打开不存在文件返回 NOENT、unlink 目录返回 ISDIR、
 *     删除文件/空目录成功、未知挂载点 stat 返回 NOENT、重复 umount 返回 NOENT。
 */
void ut_fs(void)
{
    static test_mfs_t mfs_a;
    static test_mfs_t mfs_b;
    fs_file_t f;
    fs_dir_t d;
    fs_dirent_t ent;
    fs_stat_t st;
    fs_statfs_t sfs;
    char buf[64];
    int n;

    memset(s_disk, 0xFF, sizeof(s_disk));
    memset(s_disk_b, 0xFF, sizeof(s_disk_b));

    tf_begin("fs/vfs-mount");
    TF_CHECK_INT(test_mfs_setup(&mfs_a, s_disk), FS_OK);
    TF_CHECK_INT(test_mfs_setup(&mfs_b, s_disk_b), FS_OK);
    TF_CHECK_INT(fs_mount("/a", &s_test_ops, &mfs_a), FS_OK);
    TF_CHECK_INT(fs_mount("/b", &s_test_ops, &mfs_b), FS_OK);
    TF_CHECK_INT(fs_mount("/a", &s_test_ops, &mfs_a), FS_ERR_EXIST);
    TF_CHECK_INT(fs_isdir("/a"), 1);
    TF_CHECK_INT(fs_mkdir("/a/logs"), FS_OK);
    TF_CHECK_INT(fs_mkdir("/a/logs"), FS_ERR_EXIST);
    TF_CHECK_INT(fs_isdir("/a/logs"), 1);
    tf_end();

    tf_begin("fs/file-write-read");
    memset(&f, 0, sizeof(f));
    TF_CHECK_INT(fs_open("/a/logs/a.txt",
                          FS_O_CREAT | FS_O_RDWR, &f), FS_OK);
    TF_CHECK_INT(fs_write(&f, "hello mfs", 9), 9);
    TF_CHECK_INT(fs_tell(&f), 9);
    TF_CHECK_INT(fs_size(&f), 9);
    TF_CHECK_INT(fs_seek(&f, 0, FS_SEEK_SET), FS_OK);
    memset(buf, 0, sizeof(buf));
    TF_CHECK_INT(fs_read(&f, buf, 9), 9);
    TF_CHECK_STR(buf, "hello mfs");
    TF_CHECK_INT(fs_close(&f), FS_OK);
    tf_end();

    tf_begin("fs/file-append");
    memset(&f, 0, sizeof(f));
    TF_CHECK_INT(fs_open("/a/logs/a.txt", FS_O_WRONLY | FS_O_APPEND,
                          &f), FS_OK);
    TF_CHECK_INT(fs_write(&f, "!", 1), 1);
    TF_CHECK_INT(fs_close(&f), FS_OK);
    memset(buf, 0, sizeof(buf));
    n = read_all("/a/logs/a.txt", buf, sizeof(buf));
    TF_CHECK_INT(n, 10);
    TF_CHECK_STR(buf, "hello mfs!");
    tf_end();

    tf_begin("fs/rename-stat");
    TF_CHECK_INT(fs_rename("/a/logs/a.txt", "/a/logs/b.txt"), FS_OK);
    TF_CHECK_INT(fs_exists("/a/logs/a.txt"), 0);
    TF_CHECK_INT(fs_exists("/a/logs/b.txt"), 1);
    TF_CHECK_INT(fs_stat("/a/logs/b.txt", &st), FS_OK);
    TF_CHECK_STR(st.name, "b.txt");
    TF_CHECK_INT(st.type, FS_TYPE_FILE);
    TF_CHECK_INT(st.size, 10);
    tf_end();

    tf_begin("fs/readdir");
    memset(&d, 0, sizeof(d));
    TF_CHECK_INT(fs_opendir("/a/logs", &d), FS_OK);
    n = 0;
    for (;;) {
        int rc = fs_readdir(&d, &ent);
        if (rc == 1) {
            break;
        }
        TF_CHECK_INT(rc, 0);
        if (rc != 0) {
            break;
        }
        n++;
        TF_CHECK_STR(ent.name, "b.txt");
    }
    TF_CHECK_INT(n, 1);
    TF_CHECK_INT(fs_closedir(&d), FS_OK);
    tf_end();

    tf_begin("fs/statfs");
    TF_CHECK_INT(fs_statfs("/a", &sfs), FS_OK);
    TF_CHECK_INT(sfs.total_blocks, (int)(T_BLOCK_COUNT - 2u));
    TF_CHECK_INT(sfs.block_size, (int)T_BLOCK_SIZE);
    TF_CHECK(sfs.used_blocks > 0u);
    TF_CHECK(sfs.free_bytes < sfs.total_bytes);
    tf_end();

    tf_begin("fs/remount");
    TF_CHECK_INT(fs_umount("/a"), FS_OK);
    TF_CHECK_INT(fs_mount("/a", &s_test_ops, &mfs_a), FS_OK);
    memset(buf, 0, sizeof(buf));
    n = read_all("/a/logs/b.txt", buf, sizeof(buf));
    TF_CHECK_INT(n, 10);
    TF_CHECK_STR(buf, "hello mfs!");
    tf_end();

    tf_begin("fs/vfs-multi-fs");
    TF_CHECK_INT(fs_mkdir("/b/dir"), FS_OK);
    memset(&f, 0, sizeof(f));
    TF_CHECK_INT(fs_open("/b/dir/x.txt",
                          FS_O_CREAT | FS_O_RDWR, &f), FS_OK);
    TF_CHECK_INT(fs_write(&f, "B", 1), 1);
    TF_CHECK_INT(fs_close(&f), FS_OK);
    memset(buf, 0, sizeof(buf));
    n = read_all("/b/dir/x.txt", buf, sizeof(buf));
    TF_CHECK_INT(n, 1);
    TF_CHECK_STR(buf, "B");
    /* 两个挂载点互不影响 */
    TF_CHECK_INT(fs_exists("/a/dir/x.txt"), 0);
    TF_CHECK_INT(fs_rename("/b/dir/x.txt", "/a/x.txt"),
                 FS_ERR_NOTSUP);
    tf_end();

    tf_begin("fs/exec-file");
    {
        roshell_t *rs;
        rs_err_t err;

        /* rs_exec_file：直接流式执行多行脚本（函数 + for + if），不整读文件 */
        {
            static const char s_loop_script[] =
                "function twice($a)\n"
                "return $a * 2\n"
                "end\n"
                "$i = 0\n"
                "for $i = 1,2,3 do\n"
                "$x = twice($i)\n"
                "end\n"
                "$v = 5\n"
                "if $v > 10\n"
                "$r = 1\n"
                "elseif $v > 3\n"
                "$r = 2\n"
                "else\n"
                "$r = 3\n"
                "end\n";

            memset(&f, 0, sizeof(f));
            TF_CHECK_INT(fs_open("/a/loop.txt",
                                  FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY, &f),
                         FS_OK);
            TF_CHECK_INT(fs_write(&f, s_loop_script,
                                   (uint32_t)(sizeof(s_loop_script) - 1U)),
                         (int32_t)(sizeof(s_loop_script) - 1U));
            TF_CHECK_INT(fs_close(&f), FS_OK);
        }

        rs = rs_create();
        TF_CHECK(rs != NULL);
        if (rs != NULL) {
            int32_t v = 0;

            memset(&err, 0, sizeof(err));
            TF_CHECK_INT(rs_exec_file(rs, "/a/loop.txt", &err), RS_OK);
            TF_CHECK_INT(rs_get_int(rs, "x", &v), RS_OK);
            TF_CHECK_INT(v, 6);
            TF_CHECK_INT(rs_get_int(rs, "i", &v), RS_OK);
            TF_CHECK_INT(v, 3);
            TF_CHECK_INT(rs_get_int(rs, "r", &v), RS_OK);
            TF_CHECK_INT(v, 2);

            /* 文件不存在：返回 NOT_FOUND，不崩溃 */
            memset(&err, 0, sizeof(err));
            TF_CHECK_INT(rs_exec_file(rs, "/a/none.rs", &err), RS_ERR_NOT_FOUND);
            rs_destroy(rs);
        }
    }
    tf_end();

    tf_begin("fs/errors-remove");
    memset(&f, 0, sizeof(f));
    TF_CHECK_INT(fs_open("/a/none.txt", FS_O_RDONLY, &f),
                 FS_ERR_NOENT);
    TF_CHECK_INT(fs_unlink("/a/logs"), FS_ERR_ISDIR);
    TF_CHECK_INT(fs_unlink("/a/logs/b.txt"), FS_OK);
    TF_CHECK_INT(fs_exists("/a/logs/b.txt"), 0);
    TF_CHECK_INT(fs_rmdir("/a/logs"), FS_OK);
    TF_CHECK_INT(fs_exists("/a/logs"), 0);
    TF_CHECK_INT(fs_stat("/other/x", &st), FS_ERR_NOENT);
    TF_CHECK_INT(fs_umount("/nope"), FS_ERR_NOENT);
    TF_CHECK_INT(fs_umount("/a"), FS_OK);
    TF_CHECK_INT(fs_umount("/b"), FS_OK);
    tf_end();
}
