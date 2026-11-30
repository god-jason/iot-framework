/*
 * file_stream.h - 文件字节流（VFS 适配）
 *
 * 把 vfs 文件句柄包装成 stream_t，便于用统一接口读取/写入文件：
 *   - ymodem 的 sz 源、rz 落盘；
 *   - JSON 流式解析（var_from_json_stream）直接读文件；
 *   - 日志/配置导出。
 *
 * 两种用法：
 *   1) file_stream_open()   由本对象负责打开/关闭文件；
 *   2) file_stream_attach() 直接把已有的 vfs_file_t 嵌进来（close 不关闭它，
 *      生命周期仍由调用方管理）。
 *
 * 读语义：返回 >0 字节数；文件结束返回 -1（与 stream 约定一致：<0 为 EOF）；
 * 写语义：返回写入字节数，<0 失败。
 */

#ifndef FILE_STREAM_H
#define FILE_STREAM_H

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
    vfs_file_t  owned;        /* file_stream_open 时使用 */
    bool        owns;         /* close 时是否需要关闭 file */
    bool        opened;
    bool        eof;
} file_stream_t;

/* 打开文件（flags 为 FS_O_*）；返回 0 成功，<0 失败 */
int  file_stream_open(file_stream_t *fs, const char *path, uint32_t flags);

/* 常用组合：只读 / 覆盖写 */
int  file_stream_open_read(file_stream_t *fs, const char *path);
int  file_stream_open_write(file_stream_t *fs, const char *path);

/*
 * 直接嵌入一个已经打开的文件句柄：
 *   - 不复制、不接管所有权，file_stream_close() 只解除绑定；
 *   - file 为 NULL 返回 -1。
 */
int  file_stream_attach(file_stream_t *fs, vfs_file_t *file);

bool file_stream_opened(const file_stream_t *fs);
bool file_stream_eof(const file_stream_t *fs);

/* 关闭（可重复调用）；仅当由本对象打开时才真正 vfs_close */
void file_stream_close(file_stream_t *fs);

/* 取 stream_t 接口（用于 stream_read/write/puts 等） */
stream_t *file_stream_io(file_stream_t *fs);

#ifdef __cplusplus
}
#endif

#endif /* FILE_STREAM_H */
