/*
 * http_client.c - 通用 HTTP/1.1 客户端（GET / POST / 文件下载）
 *
 * 运行在 net 的流式接口之上；ML307 等模组目标改编译模组原生实现
 * （src/network/ml307/ml307_http.c），本文件由构建系统排除。
 *
 * 请求统一携带 Connection: close，响应体读到对端关闭为止；
 * 头部逐字节读取以避免把响应体提前吞掉，读到空行后再流式回传 body。
 * 自定义请求头通过 http_header_t 数组传入，名称/值会做 CR/LF 注入校验。
 */

#include "http.h"
#include "ros.h"
#include "common.h"
#include "net_stream.h"
#include "libc/libc.h"

#include <stdio.h>
#include <stdlib.h>

#define HTTP_HDR_MAX     1024U
#define HTTP_IO_CHUNK    512U
#define HTTP_LINE_MAX    256U

/*
 * http_header_valid - 校验单个自定义请求头
 * 参数 @h: 请求头（name/value 均不能为空）
 * 返回: true 合法，false 非法。
 * 说明: 名称不得含 ':'、CR/LF；值不得含 CR/LF，防止请求头注入/拆分。
 */
/* 请求头合法性：名称非空且不含 ':'，名称/值不含 CR/LF */

static bool http_header_valid(const http_header_t *h)
{
    const char *p;

    if (h == NULL || h->name == NULL || h->name[0] == '\0' ||
        h->value == NULL) {
        return false;
    }
    for (p = h->name; *p != '\0'; p++) {
        if (*p == '\r' || *p == '\n' || *p == ':') {
            return false;
        }
    }
    for (p = h->value; *p != '\0'; p++) {
        if (*p == '\r' || *p == '\n') {
            return false;
        }
    }
    return true;
}

/*
 * http_parse_headers - 从响应头文本解析状态码与常用头
 * 参数 @hdr: 以 '\0' 结尾的完整响应头（含首行与空行）
 *      @rsp: 输出结构（可为 NULL，此时直接返回）
 * 说明: 解析 HTTP/1.x 状态码、Content-Length（不区分大小写）、Content-Type；
 *       Content-Type 超长时截断并保证 '\0' 结尾。
 * 注意: 仅支持简单头部，不处理分块传输/多值头。
 */
/* 从头部文本中取 Content-Length / Content-Type / 状态码 */
static void http_parse_headers(const char *hdr, http_response_t *rsp)
{
    const char *p = hdr;

    if (rsp == NULL) {
        return;
    }
    if (libc_starts_with(p, "HTTP/")) {
        const char *sp = strchr(p, ' ');

        if (sp != NULL) {
            int32_t v;

            if (libc_scan_int(sp + 1, NULL, 10U, &v)) {
                rsp->status = (int)v;
            }
        }
    }
    while ((p = strstr(p, "\r\n")) != NULL) {
        p += 2;
        if (libc_nicmp(p, "Content-Length:", 15U)) {
            uint32_t n;

            if (libc_scan_uint(p + 15, NULL, 10U, &n)) {
                rsp->content_length = n;
            }
        } else if (libc_nicmp(p, "Content-Type:", 13U)) {
            const char *v = libc_skip_ws(p + 13);
            const char *eol;
            size_t n;

            eol = strstr(v, "\r\n");
            n = (eol != NULL) ? (size_t)(eol - v) : strlen(v);
            if (n >= sizeof(rsp->content_type)) {
                n = sizeof(rsp->content_type) - 1U;
            }
            memcpy(rsp->content_type, v, n);
            rsp->content_type[n] = '\0';
        }
    }
}

/*
 * http_request - 执行一次 HTTP/1.1 请求（内部统一入口）
 * 参数 @method:       方法名（GET/POST 等）
 *      @url:          完整 URL（仅 http://，https 返回 NOT_SUPPORTED）
 *      @headers:      自定义头数组；header_count 非 0 时不能为 NULL
 *      @header_count: 自定义头数量
 *      @content_type: 请求体类型，NULL 时用 application/octet-stream
 *      @body/@body_len: 请求体
 *      @rsp:          响应信息输出（可为 NULL）
 *      @cb:           响应体流式回调，返回非 0 中止传输
 *      @user:         回调透传参数
 *      @timeout_ms:   连接与每次读写的超时
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_NOT_SUPPORTED / NET_ERR_IO / 连接错误
 * 说明: 统一发送 Connection: close，响应读到对端关闭为止；头部逐字节读取以
 *       避免把响应体提前吞掉；用 Content-Length 校验实际字节数，截断即失败
 *       （FOTA 下载必须能感知短包）。
 * 内存/资源: 成功或失败都会通过 close_stream 关闭 socket 与流对象；
 *       cb 收到的 chunk 为临时缓冲，不得在回调外保存。
 * 并发: 阻塞调用，不可在 ISR 中使用。
 */
static int http_request(const char *method, const char *url,
                        const http_header_t *headers, uint32_t header_count,
                        const char *content_type, const void *body,
                        uint32_t body_len, http_response_t *rsp,
                        http_body_cb cb, void *user, uint32_t timeout_ms)
{
    http_url_t u;
    net_sock_t sock;
    net_stream_t stream;
    char line[HTTP_LINE_MAX];
    char header[HTTP_HDR_MAX];
    uint32_t hlen = 0U;
    uint32_t i;
    uint8_t chunk[HTTP_IO_CHUNK];
    int n;
    int rc;

    if (method == NULL || http_url_parse(url, &u) != NET_OK) {
        return NET_ERR_PARAM;
    }
    if (u.https) {
        return NET_ERR_NOT_SUPPORTED;
    }
    if (headers == NULL && header_count != 0U) {
        return NET_ERR_PARAM;
    }
    for (i = 0U; i < header_count; i++) {
        if (!http_header_valid(&headers[i])) {
            return NET_ERR_PARAM;
        }
    }
    if (rsp != NULL) {
        memset(rsp, 0, sizeof(*rsp));
    }

    rc = net_open(&sock, NET_TCP, u.host, u.port, timeout_ms);
    if (rc != NET_OK) {
        return rc;
    }
    rc = net_stream_attach(&stream, &sock);
    if (rc != 0) {
        (void)net_close(&sock);
        return NET_ERR_IO;
    }

    n = snprintf(line, sizeof(line),
                 "%s %s HTTP/1.1\r\n"
                 "Host: %s\r\n"
                 "User-Agent: robotos-net\r\n"
                 "Accept: */*\r\n"
                 "Connection: close\r\n",
                 method, u.path, u.host);
    if (n <= 0 || n >= (int)sizeof(line)) {
        rc = NET_ERR_PARAM;
        goto close_stream;
    }
    rc = stream_write(&stream.base, line, (uint32_t)n);
    if (rc < 0) {
        goto close_stream;
    }

    /* 自定义请求头 */
    for (i = 0U; i < header_count; i++) {
        n = snprintf(line, sizeof(line), "%s: %s\r\n",
                     headers[i].name, headers[i].value);
        if (n <= 0 || n >= (int)sizeof(line)) {
            rc = NET_ERR_PARAM;
            goto close_stream;
        }
        rc = stream_write(&stream.base, line, (uint32_t)n);
        if (rc < 0) {
            goto close_stream;
        }
    }

    if (body != NULL && body_len > 0U) {
        n = snprintf(line, sizeof(line),
                     "Content-Type: %s\r\nContent-Length: %u\r\n",
                     (content_type != NULL) ? content_type
                                            : "application/octet-stream",
                     (unsigned)body_len);
        if (n <= 0 || n >= (int)sizeof(line)) {
            rc = NET_ERR_PARAM;
            goto close_stream;
        }
        rc = stream_write(&stream.base, line, (uint32_t)n);
        if (rc < 0) {
            goto close_stream;
        }
    }

    rc = stream_write(&stream.base, "\r\n", 2U);
    if (rc < 0) {
        goto close_stream;
    }
    if (body != NULL && body_len > 0U) {
        rc = stream_write(&stream.base, body, body_len);
        if (rc < 0) {
            goto close_stream;
        }
    }

    /* 逐字节读头部，直到空行 */
    while (hlen < sizeof(header) - 1U) {
        char c;

        rc = stream_read(&stream.base, &c, 1U, timeout_ms);
        if (rc <= 0) {
            rc = NET_ERR_IO;
            goto close_stream;
        }
        header[hlen++] = c;
        if (hlen >= 4U && memcmp(&header[hlen - 4U], "\r\n\r\n", 4U) == 0) {
            break;
        }
    }
    /* 头部未以空行结束说明超长或对端提前断开，剩余字节不能当作 body */
    if (hlen < 4U || memcmp(&header[hlen - 4U], "\r\n\r\n", 4U) != 0) {
        rc = NET_ERR_IO;
        goto close_stream;
    }
    header[hlen] = '\0';
    http_parse_headers(header, rsp);

    /* 流式读取响应体 */
    {
        uint32_t received = 0U;

        for (;;) {
            rc = stream_read(&stream.base, chunk, sizeof(chunk), timeout_ms);
            if (rc < 0) {
                break;              /* 对端关闭：响应体结束 */
            }
            if (rc < 0) {
                goto close_stream;
            }
            if (rc == 0) {
                /* 读超时不等于读完成：继续等待剩余数据，直到对端关闭或超时次数用尽 */
                rc = NET_ERR_IO;
                goto close_stream;
            }
            if (cb != NULL && cb(chunk, (uint32_t)rc, user) != 0) {
                rc = NET_ERR_IO;
                goto close_stream;
            }
            received += (uint32_t)rc;
        }

        /* Content-Length 与实际收到字节数不符：按截断处理（FOTA 下载必须失败） */
        if (rsp != NULL && rsp->content_length != 0U &&
            received != rsp->content_length) {
            rc = NET_ERR_IO;
            goto close_stream;
        }
    }
    rc = NET_OK;

close_stream:
    net_stream_close(&stream);
    return rc;
}

/*
 * http_get - 发起 HTTP GET 请求
 * 参数与 http_request 相同（无请求体）。
 * 返回: NET_OK / 错误码；响应体通过 cb 流式回调。
 */
int http_get(const char *url, const http_header_t *headers,
             uint32_t header_count, http_response_t *rsp, http_body_cb cb,
             void *user, uint32_t timeout_ms)
{
    return http_request("GET", url, headers, header_count, NULL, NULL, 0U,
                        rsp, cb, user, timeout_ms);
}

/*
 * http_post - 发起 HTTP POST 请求
 * 返回: NET_OK / NET_ERR_PARAM（body 为空但 body_len 非 0）/ 其它错误码
 * 说明: 请求体非空时自动补 Content-Type 与 Content-Length。
 */
int http_post(const char *url, const http_header_t *headers,
              uint32_t header_count, const char *content_type,
              const void *body, uint32_t body_len,
              http_response_t *rsp, http_body_cb cb, void *user,
              uint32_t timeout_ms)
{
    if (body == NULL && body_len != 0U) {
        return NET_ERR_PARAM;
    }
    return http_request("POST", url, headers, header_count, content_type,
                        body, body_len, rsp, cb, user, timeout_ms);
}

typedef struct {
    FILE *fp;
} http_file_t;

/*
 * http_file_write - http_get 的文件写入回调
 * 参数 @data/@len: 响应体分片；@user: http_file_t*
 * 返回: 0 成功，-1 失败（句柄为空或写入长度不符）。
 * 说明: 用 fwrite 一次写满，短写即判定失败以触发上层回滚。
 */
static int http_file_write(const uint8_t *data, uint32_t len, void *user)
{
    http_file_t *f = (http_file_t *)user;

    if (f == NULL || f->fp == NULL) {
        return -1;
    }
    return (fwrite(data, 1U, len, f->fp) == len) ? 0 : -1;
}

/*
 * http_download - 下载 URL 内容到本地文件
 * 参数 @path: 目标文件路径（不能为 NULL，已存在则覆盖）
 * 返回: NET_OK / NET_ERR_PARAM / NET_ERR_IO / 传输错误码
 * 说明: 以 "wb" 打开文件后交给 http_get 流式写入；非 2xx 状态码或传输失败时
 *       删除半成品文件，避免上层误用不完整数据。
 * 内存: 不持有 FILE*，返回前已 fclose。
 */
int http_download(const char *url, const http_header_t *headers,
                  uint32_t header_count, const char *path,
                  uint32_t timeout_ms)
{
    http_file_t f;
    http_response_t rsp;
    int rc;

    if (path == NULL) {
        return NET_ERR_PARAM;
    }
    f.fp = fopen(path, "wb");
    if (f.fp == NULL) {
        return NET_ERR_IO;
    }
    rc = http_get(url, headers, header_count, &rsp, http_file_write, &f,
                  timeout_ms);
    (void)fclose(f.fp);
    if (rc != NET_OK || rsp.status < 200 || rsp.status >= 300) {
        (void)remove(path);
        return (rc != NET_OK) ? rc : NET_ERR_IO;
    }
    return NET_OK;
}


