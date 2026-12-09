/*
 * file_stream.c - 文件字节流（VFS 适配）
 */

#include "file_stream.h"

#include "fs.h"
#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int file_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    file_stream_t *fs = (file_stream_t *)s;
    int32_t n;

    (void)timeout_ms;                       /* 本地文件：不按超时等待 */

    if (fs == NULL || !fs->opened || fs->file == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    /*
     * 读：fs_read 返回实际字节数，0 表示文件尾。
     * stream 约定 <0 为 EOF，这里把"文件尾"和"读错误"统一折算成 -1，
     * 同时置 eof 让上层（如 file_stream_eof）能区分是否正常读完。
     */
    n = fs_read(fs->file, buf, len);
    if (n > 0) {
        return (int)n;
    }
    if (n == 0) {
        fs->eof = true;                     /* 读到文件尾 */
    }
    return -1;                              /* EOF / 错误：统一视为关闭 */
}

static int file_write(stream_t *s, const void *buf, uint32_t len)
{
    file_stream_t *fs = (file_stream_t *)s;
    int32_t n;

    if (fs == NULL || !fs->opened || fs->file == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    /* 写：如实返回写入字节数；0/负值（磁盘满、只读）统一折算成 -1 */
    n = fs_write(fs->file, buf, len);
    return (n > 0) ? (int)n : -1;
}

static int file_close_cb(stream_t *s)
{
    file_stream_close((file_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void file_bind(file_stream_t *fs, fs_file_t *file, bool owns)
{
    fs->file = file;
    fs->owns = owns;
    fs->opened = true;
    fs->eof = false;
    fs->base.read = file_read;
    fs->base.write = file_write;
    fs->base.close = file_close_cb;
    fs->base.user = fs;
}

int file_stream_open(file_stream_t *fs, const char *path, uint32_t flags)
{
    int rc;

    if (fs == NULL || path == NULL) {
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    rc = fs_open(path, flags, &fs->owned);
    if (rc != FS_OK) {
        return -1;
    }
    file_bind(fs, &fs->owned, true);
    return 0;
}

int file_stream_open_read(file_stream_t *fs, const char *path)
{
    return file_stream_open(fs, path, FS_O_RDONLY);
}

int file_stream_open_write(file_stream_t *fs, const char *path)
{
    return file_stream_open(fs, path,
                            FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY);
}

int file_stream_attach(file_stream_t *fs, fs_file_t *file)
{
    if (fs == NULL || file == NULL) {
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    file_bind(fs, file, false);              /* 不接管所有权 */
    return 0;
}

bool file_stream_opened(const file_stream_t *fs)
{
    return (fs != NULL) && fs->opened;
}

bool file_stream_eof(const file_stream_t *fs)
{
    return (fs != NULL) && fs->eof;
}

int file_stream_close_ex(file_stream_t *fs)
{
    int rc = 0;

    if (fs == NULL || !fs->opened) {
        return 0;
    }
    if (fs->owns && fs->file != NULL) {
        rc = fs_close(fs->file);
    }
    fs->file = NULL;
    fs->opened = false;
    fs->owns = false;
    return rc;
}

void file_stream_close(file_stream_t *fs)
{
    (void)file_stream_close_ex(fs);
}
