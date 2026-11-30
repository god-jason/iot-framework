/*
 * var_json_file.h - var_t 与 JSON 文件的直接互转
 *
 * 在 var_json_stream 之上包一层文件流（file_stream + VFS）：
 *   var_to_json_file()   : 把 var 写成 JSON 文件（覆盖），返回写入字节数；
 *   var_from_json_file() : 从 JSON 文件读出一个值。
 *
 * 与 var_to_json/var_from_json 的区别：不构造整串内存文本，
 * 适合物模型/设备表这类"文件里、可能较大"的配置。
 *
 * 注意：
 *   - 文件名由 VFS 解析（如 "/gw/devices.json"），需要先挂载文件系统；
 *   - 解析出的字符串（键与字符串值）仍写入调用方 strbuf（借用语义），
 *     其生命周期必须覆盖 var_t 的使用期；
 *   - 字符串池不足时解析直接失败（不会静默截断），必要时调大 strcap。
 */

#ifndef VAR_JSON_FILE_H
#define VAR_JSON_FILE_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 把 v 以 JSON 写入 path（FS_O_CREAT | FS_O_TRUNC | FS_O_WRONLY）。
 * 返回写出的字节数；v/path 非法、打开失败或写失败返回 -1。
 */
int  var_to_json_file(const var_t *v, const char *path);

/*
 * 从 path 读取一个完整 JSON 值到 out。
 * 返回 true 成功；文件打开失败、流为空、格式错误或 strbuf 不足返回 false
 * （此时 *out 保持未初始化状态，调用方无需释放）。
 */
bool var_from_json_file(const char *path, var_t *out, char *strbuf,
                        uint32_t strcap);

#ifdef __cplusplus
}
#endif

#endif /* VAR_JSON_FILE_H */
