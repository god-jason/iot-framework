/*
 * fs.c - 通用文件系统错误码 + 虚拟文件系统（VFS）
 * ============================================================================
 *
 * 具体后端（littlefs / MFS / 目录等）返回的错误码与 fs_error_t 中常见项
 * 一致，这里统一提供字符串转换，避免上层依赖后端私有错误定义。
 *
 * VFS 部分维护挂载表 {前缀, 后端操作表, 后端实例}，访问路径时按最长前缀
 * 匹配，去掉挂载前缀后交给后端。不做引用计数、不限制打开句柄数量：
 *   - fs_file_t / fs_dir_t 由调用者分配；
 *   - 卸载时若仍有句柄打开，由调用者保证不再使用。
 */

#include "fs.h"

#include <string.h>

/*
 * fs_strerror - 将通用文件系统错误码转换为可读字符串
 * 参数 @error: 错误码（fs_error_t 之一，或后端映射后的同值错误码）
 * 返回: 静态字符串常量，调用者不得修改或释放；未知错误返回 "unknown error"。
 * 说明: 统一各后端错误文案，避免上层依赖后端私有错误定义。
 */
const char *fs_strerror(int error)
{
    switch (error) {
    case FS_OK:               return "ok";
    case FS_ERR_IO:           return "io error";
    case FS_ERR_NOENT:        return "no such entry";
    case FS_ERR_EXIST:        return "already exists";
    case FS_ERR_NOTDIR:       return "not a directory";
    case FS_ERR_ISDIR:        return "is a directory";
    case FS_ERR_NOTEMPTY:     return "not empty";
    case FS_ERR_BADF:         return "bad file handle";
    case FS_ERR_FBIG:         return "file too large";
    case FS_ERR_INVAL:        return "invalid argument";
    case FS_ERR_NOSPC:        return "no space left";
    case FS_ERR_NOMEM:        return "no memory";
    case FS_ERR_NOATTR:       return "no attribute";
    case FS_ERR_NAMETOOLONG:  return "name too long";
    case FS_ERR_CORRUPT:      return "corrupted";
    case FS_ERR_NOTSUP:       return "not supported";
    case FS_ERR_FORMAT:       return "not formatted";
    case FS_ERR_STATE:        return "invalid state";
    case FS_ERR_BUSY:         return "busy";
    case FS_ERR_PARAM:        return "invalid parameter";
    case FS_ERR_CRC:          return "crc error";
    case FS_ERR_VERSION:      return "version mismatch";
    case FS_ERR_READONLY:     return "read only";
    case FS_ERR_TIMEOUT:      return "timeout";
    case FS_ERR_POWERLOSS:    return "power loss";
    case FS_ERR_BADBLOCK:     return "bad block";
    default:                  return "unknown error";
    }
}

/* ================= 虚拟文件系统（VFS）：挂载与路径分发 ================= */

struct fs_mount {
    uint8_t used;
    char mp[FS_MOUNT_MAX];
    const fs_ops_t *ops;
    void *ctx;
};

static struct fs_mount s_mounts[FS_MAX_MOUNTS];

/* ---------------- 内部工具 ---------------- */

/*
 * mount_point_valid - 校验挂载点字符串格式
 * 规则: 必须以 '/' 开头；长度在 [1, FS_MOUNT_MAX) 内；除根 "/" 外不得以 '/' 结尾。
 * 返回: 1 合法，0 非法。
 * 注意: 只做格式校验，不检查该挂载点是否已被占用。
 */
/* 挂载点合法性：'/' 开头，除根外不以 '/' 结尾，长度受限 */
static int mount_point_valid(const char *mp)
{
    size_t len;

    if (mp == NULL || mp[0] != '/') {
        return 0;
    }
    len = strlen(mp);
    if (len == 0u || len >= FS_MOUNT_MAX) {
        return 0;
    }
    if (len > 1u && mp[len - 1u] == '/') {
        return 0;
    }
    return 1;
}

/*
 * mount_find - 按挂载点字符串精确查找挂载表项
 * 参数 @mp: 挂载点路径，需已通过格式校验
 * 返回: 命中的挂载表项指针；未找到返回 NULL。
 * 注意: 返回的是静态挂载表的可写指针，调用者不应在无同步保护时并发挂载/卸载。
 */
/* 精确查找挂载点 */
static struct fs_mount *mount_find(const char *mp)
{
    uint32_t i;

    for (i = 0u; i < FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used != 0u && strcmp(s_mounts[i].mp, mp) == 0) {
            return &s_mounts[i];
        }
    }
    return NULL;
}

/*
 * path_resolve - 把 VFS 绝对路径解析为挂载点 + 后端相对路径
 * 参数 @path: 以 '/' 开头的 VFS 路径
 *      @out:  输出命中的挂载点（最长前缀匹配）
 *      @rel:  输出去掉挂载前缀后的相对路径；根挂载点则原样复制
 *      @cap:  rel 缓冲区容量
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT（无匹配挂载点）/ FS_ERR_NAMETOOLONG
 * 注意: 前缀匹配要求挂载点后紧跟 '/' 或 '\0'，避免 "/ab" 误命中 "/a"；
 *       相对路径长度必须小于 cap（含结尾 '\0'）。
 */
/*
 * 按最长前缀匹配找到挂载点，并生成后端相对路径。
 * 相对路径最多 FS_PATH_MAX 字节。
 */
static int path_resolve(const char *path, struct fs_mount **out,
                        char *rel, size_t cap)
{
    struct fs_mount *best = NULL;
    size_t best_len = 0u;
    uint32_t i;

    if (path == NULL || path[0] != '/') {
        return FS_ERR_INVAL;
    }

    for (i = 0u; i < FS_MAX_MOUNTS; i++) {
        struct fs_mount *m = &s_mounts[i];
        size_t len;

        if (m->used == 0u) {
            continue;
        }
        len = strlen(m->mp);
        if (len > 1u) {
            if (strncmp(path, m->mp, len) != 0) {
                continue;
            }
            if (path[len] != '\0' && path[len] != '/') {
                continue;
            }
        }
        /* 根挂载点匹配所有绝对路径 */
        if (best == NULL || len > best_len) {
            best = m;
            best_len = len;
        }
    }

    if (best == NULL) {
        return FS_ERR_NOENT;
    }

    if (best_len <= 1u) {
        if (strlen(path) >= cap) {
            return FS_ERR_NAMETOOLONG;
        }
        strcpy(rel, path);
    } else {
        const char *sub = path + best_len;

        if (*sub == '\0') {
            sub = "/";
        }
        if (strlen(sub) >= cap) {
            return FS_ERR_NAMETOOLONG;
        }
        strcpy(rel, sub);
    }

    *out = best;
    return FS_OK;
}

/*
 * file_valid - 判断文件句柄是否处于“已打开且所属挂载仍有效”的状态
 * 返回: 非 0 有效，0 无效。
 * 用途: 各文件接口的统一入参防护，避免使用已关闭或已卸载的句柄。
 */
static int file_valid(const fs_file_t *file)
{
    return (file != NULL && file->used != 0u && file->mnt != NULL &&
            file->mnt->used != 0u);
}

/*
 * dir_valid - 判断目录句柄是否处于“已打开且所属挂载仍有效”的状态
 * 返回: 非 0 有效，0 无效。
 * 用途: 目录接口的统一入参防护。
 */
static int dir_valid(const fs_dir_t *dir)
{
    return (dir != NULL && dir->used != 0u && dir->mnt != NULL &&
            dir->mnt->used != 0u);
}

/* ---------------- 挂载管理 ---------------- */

/*
 * fs_mount - 注册挂载点并把后端实例接入 VFS
 * 参数 @mp:  挂载点（'/' 开头，长度受限）
 *      @ops: 后端操作表，mount 回调必须非空
 *      @ctx: 后端实例指针，原样保存并透传给各回调
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_EXIST（重复挂载）/ FS_ERR_NOSPC（表满）/
 *       后端 mount 的错误码
 * 注意: 先调用后端 mount 成功后才占用挂载槽；不做引用计数。
 */
int fs_mount(const char *mp, const fs_ops_t *ops, void *ctx)
{
    struct fs_mount *slot = NULL;
    uint32_t i;
    int err;

    if (mp == NULL || ops == NULL || ops->mount == NULL) {
        return FS_ERR_INVAL;
    }
    if (!mount_point_valid(mp)) {
        return FS_ERR_INVAL;
    }
    if (mount_find(mp) != NULL) {
        return FS_ERR_EXIST;
    }

    for (i = 0u; i < FS_MAX_MOUNTS; i++) {
        if (s_mounts[i].used == 0u) {
            slot = &s_mounts[i];
            break;
        }
    }
    if (slot == NULL) {
        return FS_ERR_NOSPC;
    }

    err = ops->mount(ctx);
    if (err != FS_OK) {
        return err;
    }

    memset(slot, 0, sizeof(*slot));
    slot->used = 1u;
    strncpy(slot->mp, mp, sizeof(slot->mp) - 1u);
    slot->ops = ops;
    slot->ctx = ctx;
    return FS_OK;
}

/*
 * fs_umount - 卸载指定挂载点
 * 参数 @mp: 挂载点路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / 后端 unmount 的错误码
 * 注意: 即使后端 unmount 失败也会清空挂载槽；调用者需保证没有仍在使用中的
 *       文件/目录句柄。
 */
int fs_umount(const char *mp)
{
    struct fs_mount *m;
    int err;

    if (mp == NULL) {
        return FS_ERR_INVAL;
    }
    m = mount_find(mp);
    if (m == NULL) {
        return FS_ERR_NOENT;
    }

    err = (m->ops->unmount != NULL) ? m->ops->unmount(m->ctx) : FS_OK;
    m->used = 0u;
    return err;
}

/*
 * fs_format - 对已挂载的后端执行格式化
 * 参数 @mp: 已挂载的挂载点路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端 format 错误码
 * 注意: 会销毁该挂载点上的全部数据，应确保没有打开中的句柄。
 */
int fs_format(const char *mp)
{
    struct fs_mount *m;

    if (mp == NULL) {
        return FS_ERR_INVAL;
    }
    m = mount_find(mp);
    if (m == NULL) {
        return FS_ERR_NOENT;
    }
    if (m->ops->format == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->format(m->ctx);
}

/*
 * fs_statfs - 查询容量信息
 * 参数 @path: 挂载点或挂载内任意路径，仅用其前缀定位后端
 *      @stat: 输出结构，不能为 NULL
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 * 注意: 结果由后端填充，不同后端字段精度不同。
 */
int fs_statfs(const char *path, fs_statfs_t *stat)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    int err;

    if (stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->statfs == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->statfs(m->ctx, stat);
}

/* ---------------- 文件操作 ---------------- */

/*
 * fs_open - 打开或创建文件
 * 参数 @path: VFS 路径
 *      @flags: FS_O_* 组合，具体语义由后端解释
 *      @file: 调用者分配的句柄，要求 used==0；成功后置为已用
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 * 内存: file 归调用者所有；内部 fp 由后端分配，须由 fs_close 释放。
 */
int fs_open(const char *path, uint32_t flags, fs_file_t *file)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    void *fp = NULL;
    int err;

    if (file == NULL || file->used != 0u) {
        return FS_ERR_INVAL;
    }
    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->open == NULL) {
        return FS_ERR_NOTSUP;
    }
    err = m->ops->open(m->ctx, rel, flags, &fp);
    if (err != FS_OK) {
        return err;
    }
    file->mnt = m;
    file->fp = fp;
    file->flags = flags;
    file->used = 1u;
    return FS_OK;
}

/*
 * fs_close - 关闭文件句柄并释放后端资源
 * 返回: FS_OK / FS_ERR_BADF / 后端 close 错误码
 * 注意: 无论后端 close 是否成功都会把 used 清零，避免句柄泄漏。
 */
int fs_close(fs_file_t *file)
{
    int err;

    if (!file_valid(file)) {
        return FS_ERR_BADF;
    }
    err = (file->mnt->ops->close != NULL)
              ? file->mnt->ops->close(file->mnt->ctx, file->fp) : FS_OK;
    file->used = 0u;
    return err;
}

/*
 * fs_read - 从当前文件位置读取数据
 * 返回: 实际读到的字节数（0 表示 EOF）或负错误码；句柄无效或后端未实现 read
 *       时返回 FS_ERR_BADF。
 * 注意: 返回值可能小于请求长度，调用者需循环读取。
 */
int32_t fs_read(fs_file_t *file, void *buf, uint32_t size)
{
    if (!file_valid(file) || file->mnt->ops->read == NULL) {
        return FS_ERR_BADF;
    }
    return file->mnt->ops->read(file->mnt->ctx, file->fp, buf, size);
}

/*
 * fs_write - 向当前文件位置写入数据
 * 返回: 实际写入的字节数或负错误码；句柄无效或后端未实现 write 时返回
 *       FS_ERR_BADF。
 * 注意: 可能短写，调用者需检查返回值并循环补齐。
 */
int32_t fs_write(fs_file_t *file, const void *buf, uint32_t size)
{
    if (!file_valid(file) || file->mnt->ops->write == NULL) {
        return FS_ERR_BADF;
    }
    return file->mnt->ops->write(file->mnt->ctx, file->fp, buf, size);
}

/*
 * fs_seek - 调整文件读写位置
 * 参数 @offset: 相对偏移
 *      @whence: 起点（FS_SEEK_SET / FS_SEEK_CUR / FS_SEEK_END，由后端解释）
 * 返回: FS_OK 或负错误码；句柄无效时返回 FS_ERR_BADF。
 */
int fs_seek(fs_file_t *file, int32_t offset, int whence)
{
    if (!file_valid(file) || file->mnt->ops->seek == NULL) {
        return FS_ERR_BADF;
    }
    return file->mnt->ops->seek(file->mnt->ctx, file->fp, offset, whence);
}

/*
 * fs_tell - 获取当前文件读写位置
 * 返回: 位置（>=0）或负错误码；句柄无效或后端未实现时返回 FS_ERR_BADF。
 */
int32_t fs_tell(fs_file_t *file)
{
    if (!file_valid(file) || file->mnt->ops->tell == NULL) {
        return FS_ERR_BADF;
    }
    return file->mnt->ops->tell(file->mnt->ctx, file->fp);
}

/*
 * fs_size - 获取文件大小
 * 返回: 文件字节数；句柄无效或后端未实现 size 时返回 0。
 * 注意: 0 无法区分“空文件”和“查询失败”，需要错误信息时改用 fs_stat。
 */
uint32_t fs_size(fs_file_t *file)
{
    if (!file_valid(file) || file->mnt->ops->size == NULL) {
        return 0u;
    }
    return file->mnt->ops->size(file->mnt->ctx, file->fp);
}

/* ---------------- 命名空间操作 ---------------- */

/*
 * fs_stat - 查询路径元信息
 * 参数 @path: VFS 路径
 *      @stat: 输出结构，不能为 NULL
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 * 注意: name 字段由后端填写，可能被截断，取决于后端实现。
 */
int fs_stat(const char *path, fs_stat_t *stat)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    int err;

    if (stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->stat == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->stat(m->ctx, rel, stat);
}

/*
 * fs_exists - 判断路径是否存在
 * 返回: 1 存在，0 不存在，负值表示其它错误（例如 FS_ERR_IO）。
 * 注意: 仅把 FS_ERR_NOENT 折叠为 0，其它后端错误原样返回。
 */
int fs_exists(const char *path)
{
    fs_stat_t st;
    int err = fs_stat(path, &st);

    if (err == FS_OK) {
        return 1;
    }
    return (err == FS_ERR_NOENT) ? 0 : err;
}

/*
 * fs_isdir - 判断路径是否为目录
 * 返回: 1 是目录，0 不是目录或不存在，负值表示其它错误。
 */
int fs_isdir(const char *path)
{
    fs_stat_t st;
    int err = fs_stat(path, &st);

    if (err == FS_OK) {
        return (st.type == FS_TYPE_DIR) ? 1 : 0;
    }
    return (err == FS_ERR_NOENT) ? 0 : err;
}

/*
 * fs_mkdir - 创建目录
 * 参数 @path: VFS 路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT（挂载点不存在）/ FS_ERR_NOTSUP /
 *       后端错误码（如 FS_ERR_EXIST）
 */
int fs_mkdir(const char *path)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    int err;

    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->mkdir == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->mkdir(m->ctx, rel);
}

/*
 * fs_rmdir - 删除空目录
 * 参数 @path: VFS 路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 *       （非空目录通常返回 FS_ERR_NOTEMPTY）
 */
int fs_rmdir(const char *path)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    int err;

    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->rmdir == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->rmdir(m->ctx, rel);
}

/*
 * fs_unlink - 删除文件
 * 参数 @path: VFS 路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 *       （对目录通常返回 FS_ERR_ISDIR）
 */
int fs_unlink(const char *path)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    int err;

    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->unlink == NULL) {
        return FS_ERR_NOTSUP;
    }
    return m->ops->unlink(m->ctx, rel);
}

/*
 * fs_rename - 重命名/移动文件或目录
 * 参数 @oldpath: 源路径
 *      @newpath: 目标路径
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTSUP / 后端错误码
 * 注意: 源与目标必须位于同一挂载点，跨挂载点直接返回 FS_ERR_NOTSUP。
 */
int fs_rename(const char *oldpath, const char *newpath)
{
    struct fs_mount *om;
    struct fs_mount *nm;
    char orel[FS_PATH_MAX + 1];
    char nrel[FS_PATH_MAX + 1];
    int err;

    err = path_resolve(oldpath, &om, orel, sizeof(orel));
    if (err != FS_OK) {
        return err;
    }
    err = path_resolve(newpath, &nm, nrel, sizeof(nrel));
    if (err != FS_OK) {
        return err;
    }
    if (om != nm) {
        return FS_ERR_NOTSUP;            /* 不支持跨挂载点重命名 */
    }
    if (om->ops->rename == NULL) {
        return FS_ERR_NOTSUP;
    }
    return om->ops->rename(om->ctx, orel, nrel);
}

/* ---------------- 目录遍历 ---------------- */

/*
 * fs_opendir - 打开目录用于遍历
 * 参数 @path: VFS 目录路径
 *      @dir:  调用者分配的句柄，要求 used==0；成功后置为已用
 * 返回: FS_OK / FS_ERR_INVAL / FS_ERR_NOENT / FS_ERR_NOTDIR / FS_ERR_NOTSUP /
 *       后端错误码
 * 内存: dir 归调用者所有；内部 dp 由后端分配，须由 fs_closedir 释放。
 */
int fs_opendir(const char *path, fs_dir_t *dir)
{
    struct fs_mount *m;
    char rel[FS_PATH_MAX + 1];
    void *dp = NULL;
    int err;

    if (dir == NULL || dir->used != 0u) {
        return FS_ERR_INVAL;
    }
    err = path_resolve(path, &m, rel, sizeof(rel));
    if (err != FS_OK) {
        return err;
    }
    if (m->ops->opendir == NULL) {
        return FS_ERR_NOTSUP;
    }
    err = m->ops->opendir(m->ctx, rel, &dp);
    if (err != FS_OK) {
        return err;
    }
    dir->mnt = m;
    dir->dp = dp;
    dir->used = 1u;
    return FS_OK;
}

/*
 * fs_readdir - 读取下一个目录项
 * 参数 @dir:   已打开的目录句柄
 *      @entry: 输出目录项，不能为 NULL
 * 返回: 0 读到有效条目；1 遍历结束；负错误码（句柄无效为 FS_ERR_BADF）
 * 注意: 后端约定 1 表示结束，上层需据此停止循环。
 */
int fs_readdir(fs_dir_t *dir, fs_dirent_t *entry)
{
    if (!dir_valid(dir) || dir->mnt->ops->readdir == NULL || entry == NULL) {
        return FS_ERR_BADF;
    }
    return dir->mnt->ops->readdir(dir->mnt->ctx, dir->dp, entry);
}

/*
 * fs_closedir - 关闭目录句柄并释放后端资源
 * 返回: FS_OK / FS_ERR_BADF / 后端 closedir 错误码
 * 注意: 无论后端 closedir 是否成功都会把 used 清零。
 */
int fs_closedir(fs_dir_t *dir)
{
    int err;

    if (!dir_valid(dir)) {
        return FS_ERR_BADF;
    }
    err = (dir->mnt->ops->closedir != NULL)
              ? dir->mnt->ops->closedir(dir->mnt->ctx, dir->dp) : FS_OK;
    dir->used = 0u;
    return err;
}
