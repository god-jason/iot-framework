/*
 * stream_file.h - 文件字节流（VFS 适配）
 *
 * 把 vfs 文件句柄包装成 stream_t，便于用统一接口读取/写入文件：
 *   - ymodem 的 sz 源、rz 落盘；
 *   - JSON 流式解析（var_from_json_stream）直接读文件；
 *   - 日志/配置导出。
 *
 * 两种用法：
 *   1) stream_file_open()   由本对象负责打开/关闭文件；
 *   2) stream_file_attach() 直接把已有的 vfs_file_t 嵌进来（close 不关闭它，
 *      生命周期仍由调用方管理）。
 *
 * 读语义：返回 >0 字节数；文件结束返回 -1（与 stream 约定一致：<0 为 EOF）；
 * 写语义：返回写入字节数，<0 失败。
 */

#ifndef STREAM_FILE_H
#define STREAM_FILE_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "vfs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t    base;         /* 必须是第一个成员（便于强转） */
    vfs_file_t *file;         /* 指向的文件句柄（自有或外部嵌入） */
    vfs_file_t  owned;        /* stream_file_open 时使用 */
    bool        owns;         /* close 时是否需要关闭 file */
    bool        opened;
    bool        eof;
} stream_file_t;

/* 打开文件（flags 为 FS_O_*）；返回 0 成功，<0 失败 */
int  stream_file_open(stream_file_t *fs, const char *path, uint32_t flags);

/* 常用组合：只读 / 覆盖写 */
int  stream_file_open_read(stream_file_t *fs, const char *path);
int  stream_file_open_write(stream_file_t *fs, const char *path);

/*
 * 直接嵌入一个已经打开的文件句柄：
 *   - 不复制、不接管所有权，stream_file_close() 只解除绑定；
 *   - file 为 NULL 返回 -1。
 */
int  stream_file_attach(stream_file_t *fs, vfs_file_t *file);

bool stream_file_opened(const stream_file_t *fs);
bool stream_file_eof(const stream_file_t *fs);

/* 关闭（可重复调用）；仅当由本对象打开时才真正 vfs_close */
void stream_file_close(stream_file_t *fs);

/* 取 stream_t 接口（用于 stream_read/write/puts 等） */
stream_t *stream_file_stream(stream_file_t *fs);

#ifdef __cplusplus
}
#endif

#endif /* STREAM_FILE_H */
