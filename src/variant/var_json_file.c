/*
 * var_json_file.c - var_t 与 JSON 文件的直接互转
 *
 * 全部逻辑复用 var_json_stream：
 *   var_to_json_stream()   -> 边生成边写文件；
 *   var_from_json_stream() -> 边读边解析，凑够一个完整值即返回。
 * 这里只负责文件流的打开/关闭与错误码归一。
 */

#include "var_json_file.h"
#include "var_json_stream.h"

#include "file_stream.h"

int var_to_json_file(const var_t *v, const char *path)
{
    file_stream_t fs;
    int n;

    if (v == NULL || path == NULL) {
        return -1;
    }
    if (file_stream_open_write(&fs, path) != 0) {
        return -1;
    }
    n = var_to_json_stream(v, file_stream_io(&fs));
    file_stream_close(&fs);             /* 关闭即提交（VFS 层负责落盘） */
    return n;
}

bool var_from_json_file(const char *path, var_t *out, char *strbuf,
                        uint32_t strcap)
{
    file_stream_t fs;
    bool ok;

    if (path == NULL || out == NULL) {
        return false;
    }
    if (file_stream_open_read(&fs, path) != 0) {
        return false;
    }
    ok = var_from_json_stream(file_stream_io(&fs), out, strbuf, strcap);
    file_stream_close(&fs);
    return ok;
}
