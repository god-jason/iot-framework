/*
 * var_json_stream.h - var_t 与 JSON 的流式互转（stream_t）
 *
 * 与 var_json.h 的区别：
 *   - var_to_json / var_from_json_ex 需要一段完整文本；
 *   - 本模块直接面向字节流：输出边生成边写，输入边读边累积，
 *     适合 UART/管道/网络连接，以及不方便放整串 JSON 的场景。
 *
 * 依赖：stream_t（read/write 回调），字符串规则与 var_json_ex 一致
 *       （解析出的字符串写入调用方 strbuf，借用语义）。
 */

#ifndef VAR_JSON_STREAM_H
#define VAR_JSON_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "ros_io.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 流式序列化：递归遍历 v，把 JSON 文本直接写入 out（不构造完整字符串）。
 * 内部只保留几百字节的暂存区，写完即刷出。
 * 返回写出的字节数；v/out 非法、写失败或深度超限返回 -1。
 */
int  var_to_json_stream(const var_t *v, stream_t *out);

/*
 * 流式反序列化：从 in 逐字节读取"一个完整 JSON 值"（对象/数组/标量均可）。
 *   - 对象/数组以括号配平为结束，标量以空白/EOF 为结束；
 *   - 字符串写入调用方 strbuf（与 var_from_json_ex 规则一致）；
 *   - 累积缓冲上限 VAR_JSON_STREAM_MAX（默认 4096，可编译期覆盖）。
 * 返回 true 成功；流为空、不完整或解析失败返回 false。
 */
bool var_from_json_stream(stream_t *in, var_t *out, char *strbuf,
                          uint32_t strcap);

#ifdef __cplusplus
}
#endif

#endif /* VAR_JSON_STREAM_H */
