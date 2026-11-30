/*
 * stream_file.c - 文件字节流（VFS 适配）
 */

#include "stream_file.h"

#include "fs.h"
#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int file_read(stream_t *s, void *buf, uint32_t len)
{
    stream_file_t *fs = (stream_file_t *)s;
    int32_t n;

    if (fs == NULL || !fs->opened || fs->file == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    n = vfs_read(fs->file, buf, len);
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
    stream_file_t *fs = (stream_file_t *)s;
    int32_t n;

    if (fs == NULL || !fs->opened || fs->file == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    n = vfs_write(fs->file, buf, len);
    return (n > 0) ? (int)n : -1;
}

static int file_close_cb(stream_t *s)
{
    stream_file_close((stream_file_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void file_bind(stream_file_t *fs, vfs_file_t *file, bool owns)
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

int stream_file_open(stream_file_t *fs, const char *path, uint32_t flags)
{
    int rc;

    if (fs == NULL || path == NULL) {
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    rc = vfs_open(path, flags, &fs->owned);
    if (rc != FS_OK) {
        return -1;
    }
    file_bind(fs, &fs->owned, true);
    return 0;
}

int stream_file_open_read(stream_file_t *fs, const char *path)
{
    return stream_file_open(fs, path, FS_O_RDONLY);
}

int stream_file_open_write(stream_file_t *fs, const char *path)
{
    return stream_file_open(fs, path,
                            FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY);
}

int stream_file_attach(stream_file_t *fs, vfs_file_t *file)
{
    if (fs == NULL || file == NULL) {
        return -1;
    }
    memset(fs, 0, sizeof(*fs));
    file_bind(fs, file, false);              /* 不接管所有权 */
    return 0;
}

bool stream_file_opened(const stream_file_t *fs)
{
    return (fs != NULL) && fs->opened;
}

bool stream_file_eof(const stream_file_t *fs)
{
    return (fs != NULL) && fs->eof;
}

void stream_file_close(stream_file_t *fs)
{
    if (fs == NULL || !fs->opened) {
        return;
    }
    if (fs->owns && fs->file != NULL) {
        (void)vfs_close(fs->file);
    }
    fs->file = NULL;
    fs->opened = false;
    fs->owns = false;
}

stream_t *stream_file_stream(stream_file_t *fs)
{
    return (fs != NULL) ? &fs->base : NULL;
}
