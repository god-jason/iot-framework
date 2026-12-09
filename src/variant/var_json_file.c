/*
 * var_json_file.c - var_t 与 JSON 文件的直接互转
 *
 * 全部逻辑复用 var_json_stream：
 *   var_to_json_stream()   -> 边生成边写文件；
 *   var_from_json_stream() -> 边读边解析，凑够一个完整值即返回。
 * 这里只负责文件流的打开/关闭与错误码归一。
 */

#include "var_json_file.h"
#include "var_json.h"

#include "file_stream.h"

int var_to_json_file(const var_t *v, const char *path)
{
    file_stream_t fs;
    int n;
    int rc;

    if (v == NULL || path == NULL) {
        return -1;
    }
    if (file_stream_open_write(&fs, path) != 0) {
        return -1;
    }
    n = var_to_json_stream(v, (stream_t *)&fs);
    rc = file_stream_close_ex(&fs);     /* 关闭即提交，返回落盘结果 */
    if (n < 0) {
        return n;
    }
    return (rc < 0) ? rc : n;
}

/* 解析后检查文件剩余内容是否只有 JSON 空白 */
static bool vj_file_rest_blank(file_stream_t *fs)
{
    uint8_t buf[32];

    for (;;) {
        int n = stream_read((stream_t *)fs, buf, sizeof(buf), 0U);
        int i;

        if (n <= 0) {
            return true;                /* EOF / 无更多数据 */
        }
        for (i = 0; i < n; i++) {
            char c = (char)buf[i];

            if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
                return false;
            }
        }
    }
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
    ok = var_from_json_stream((stream_t *)&fs, out, strbuf, strcap);
    if (ok && !vj_file_rest_blank(&fs)) {
        var_free(out);                  /* 尾部还有内容：不是单个 JSON 文件 */
        var_init(out);
        ok = false;
    }
    file_stream_close(&fs);
    return ok;
}
