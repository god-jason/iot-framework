/*
 * http_url.c - HTTP URL 解析（通用，所有后端共用）
 */

#include "http.h"
#include "ros.h"
#include "common.h"
#include "libc/libc.h"

#include <stdio.h>
#include <stdlib.h>

/*
 * http_url_parse - 解析 HTTP URL 为 host/port/path
 * 参数 @url: 以 http:// 或 https:// 开头的完整 URL
 *      @out: 输出结构（内部先清零，port 默认 80）
 * 返回: NET_OK / NET_ERR_PARAM（协议不支持、主机为空/超长、端口非法、路径超长）
 * 说明: 支持 http/https 前缀（不区分大小写），端口可省略；主机后必须为 ':'
 *       或 '/' 或结尾；路径缺省为 "/"。
 * 注意: 仅做字符串拆分，不做 DNS 解析；https 只置标志，不负责 TLS。
 */
int http_url_parse(const char *url, http_url_t *out)
{
    const char *p;
    const char *host_start;
    const char *host_end;
    size_t host_len;
    size_t path_len;

    if (url == NULL || out == NULL) {
        return NET_ERR_PARAM;
    }
    memset(out, 0, sizeof(*out));
    out->port = 80U;

    if (libc_nicmp(url, "https://", 8U)) {
        p = url + 8;
        out->https = true;
    } else if (libc_nicmp(url, "http://", 7U)) {
        p = url + 7;
    } else {
        return NET_ERR_PARAM;
    }

    host_start = p;
    while (*p != '\0' && *p != ':' && *p != '/') {
        p++;
    }
    host_end = p;
    host_len = (size_t)(host_end - host_start);
    if (host_len == 0U || host_len >= sizeof(out->host)) {
        return NET_ERR_PARAM;
    }
    memcpy(out->host, host_start, host_len);
    out->host[host_len] = '\0';

    if (*p == ':') {
        const char *end = NULL;
        uint32_t port;

        p++;
        if (!libc_scan_uint(p, &end, 10U, &port) ||
            end == p || port == 0U || port > 65535U) {
            return NET_ERR_PARAM;
        }
        out->port = (uint16_t)port;
        p = end;
    }

    if (*p == '\0') {
        (void)snprintf(out->path, sizeof(out->path), "/");
    } else if (*p == '/') {
        path_len = strlen(p);
        if (path_len >= sizeof(out->path)) {
            return NET_ERR_PARAM;
        }
        memcpy(out->path, p, path_len + 1U);
    } else {
        return NET_ERR_PARAM;
    }
    return NET_OK;
}
