#ifndef YMODEM_H
#define YMODEM_H

/*
 * ymodem.h - YMODEM 协议核心（单文件收发，不依赖文件系统与串口）
 *
 * 只实现 YMODEM-1K/128 的“单文件”子集：
 *   · 发送：等对端 'C' -> block0(文件名 + 大小) -> 数据块 -> EOT
 *   · 接收：反复发 'C' -> 收 block0 -> 数据块 -> EOT
 * 不处理批量传输的“第二个空 block0”（连续多文件），需要时在命令层循环调用。
 *
 * 字节通道与存储都由调用方注入：
 *   ym_io_t    字节收发（读带超时），适配 UART / ros_io_t / 内存
 *   ym_sink_t  接收端落盘（open/write/close），命令层用 VFS 适配
 *   ym_source_t 发送端读源
 *
 * 包格式（标准 YMODEM）：SOH|STX, seq, ~seq, data(128/1024), CRC16-H, CRC16-L，
 * CRC 覆盖 data 部分（XMODEM 多项式 0x1021，初值 0）。
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 控制字符 */
#define YM_SOH      0x01U
#define YM_STX      0x02U
#define YM_EOT      0x04U
#define YM_ACK      0x06U
#define YM_NAK      0x15U
#define YM_CAN      0x18U
#define YM_CRC_REQ  0x43U       /* 'C'：请求 CRC 模式 */
#define YM_SUB      0x1AU       /* 0x1A 填充 / 文件名结束后的空字节 */

/* 包尺寸 */
#define YM_DATA_128 128U
#define YM_DATA_1K  1024U
#define YM_PKT_MAX  (YM_DATA_1K + 5U)

/* 返回值（与 RS_ERR_* 兼容：负值即错误） */
#define YM_OK           0
#define YM_ERR_PARAM   -1
#define YM_ERR_TIMEOUT -2
#define YM_ERR_PROTO   -3
#define YM_ERR_CRC     -4
#define YM_ERR_CANCEL  -5
#define YM_ERR_IO      -6
#define YM_ERR_NOMEM   -7

/* 字节通道：read 返回 >0 读到的字节数，0 超时，<0 错误 */
typedef struct {
    int   (*read)(void *ctx, uint8_t *buf, uint32_t len, uint32_t timeout_ms);
    int   (*write)(void *ctx, const uint8_t *buf, uint32_t len);
    void   *ctx;
} ym_io_t;

/* 接收端落盘：open 拿到句柄，write 追加，close 提交/回滚 */
typedef struct {
    int   (*open)(void *ctx, const char *name, uint32_t size, void **fh);
    int   (*write)(void *ctx, void *fh, const void *data, uint32_t len);
    int   (*close)(void *ctx, void *fh, bool ok);
    void   *ctx;
} ym_sink_t;

/* 发送端读源：fh 为打开的文件/流句柄；返回 >0 读到的字节数，0 EOF，<0 错误 */
typedef int (*ym_source_t)(void *fh, void *buf, uint32_t len);

/* 传输统计 */
typedef struct {
    char     name[64];      /* 文件名（收发均填） */
    uint32_t size;          /* 文件大小（接收时取自 block0） */
    uint32_t bytes;         /* 实际传输字节数 */
    uint32_t blocks;        /* 数据块数 */
    uint32_t retries;       /* 重传次数 */
} ym_stat_t;

/* 超时与重传参数 */
typedef struct {
    uint32_t timeout_ms;    /* 等一个包/ACK 的超时，默认 3000 */
    uint32_t handshake_ms;  /* 等 'C' 或 block0 的总时长，默认 30000 */
    uint8_t  max_retry;     /* 单包重传上限，默认 10 */
    bool     use_1k;        /* 发送用 1KB 包（接收自动识别），默认 true */
} ym_opts_t;

/* 发送一个文件：name/size 由调用方给出，rd 提供内容 */
int ym_send(const ym_io_t *io, const char *name, uint32_t size,
            ym_source_t rd, void *fh, const ym_opts_t *opts, ym_stat_t *st);

/* 接收一个文件：文件名/大小来自对端 block0，写入 sink */
int ym_recv(const ym_io_t *io, const ym_sink_t *sink,
            const ym_opts_t *opts, ym_stat_t *st);

/* CRC16-XMODEM（供自测与包校验） */
uint16_t ym_crc16(const uint8_t *data, uint32_t len);

/* 错误码转文本 */
const char *ym_strerror(int rc);

#ifdef __cplusplus
}
#endif

#endif /* YMODEM_H */
