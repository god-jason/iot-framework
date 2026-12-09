/*
 * ymodem.c - YMODEM 协议核心（单文件收发）
 *
 * 状态机很小：发送端等 'C' -> block0 -> 数据块 -> EOT；
 * 接收端发 'C' -> block0 -> ACK+'C' -> 数据块 -> EOT -> ACK。
 * 每个包都带 CRC16，出错/超时重发，超过 max_retry 放弃。
 *
 * 说明：包缓冲用文件内静态数组（1KB 级），同一时刻只允许一个传输
 * （多个会话同时 rz/sz 会互相覆盖缓冲）。命令层用互斥量做了串行化。
 */

#include "ymodem.h"
#include "ros.h"

#include <string.h>

/* 发送/接收包缓冲（单传输串行使用） */
static uint8_t s_tx[YM_PKT_MAX];
static uint8_t s_rx[YM_PKT_MAX];

/* ------------------------------ 基础工具 ------------------------------ */

uint16_t ym_crc16(const uint8_t *data, uint32_t len)
{
    uint16_t crc = 0U;
    uint32_t i;
    uint8_t b;

    if (data == NULL) {
        return 0U;
    }
    for (i = 0U; i < len; i++) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (b = 0U; b < 8U; b++) {
            crc = ((crc & 0x8000U) != 0U) ? (uint16_t)((crc << 1) ^ 0x1021U)
                                          : (uint16_t)(crc << 1);
        }
    }
    return crc;
}

const char *ym_strerror(int rc)
{
    switch (rc) {
    case YM_OK:          return "ok";
    case YM_ERR_PARAM:   return "bad parameter";
    case YM_ERR_TIMEOUT: return "timeout";
    case YM_ERR_PROTO:   return "protocol error";
    case YM_ERR_CRC:     return "crc error";
    case YM_ERR_CANCEL:  return "cancelled by peer";
    case YM_ERR_IO:      return "io error";
    case YM_ERR_NOMEM:   return "out of memory";
    default:             return "failed";
    }
}

static ym_opts_t ym_opt(const ym_opts_t *in)
{
    ym_opts_t o = { 3000U, 30000U, 10U, true };

    if (in != NULL) {
        if (in->timeout_ms != 0U) {
            o.timeout_ms = in->timeout_ms;
        }
        if (in->handshake_ms != 0U) {
            o.handshake_ms = in->handshake_ms;
        }
        if (in->max_retry != 0U) {
            o.max_retry = in->max_retry;
        }
        o.use_1k = in->use_1k;
    }
    return o;
}

static void ym_stat_init(ym_stat_t *st, const char *name, uint32_t size)
{
    if (st == NULL) {
        return;
    }
    memset(st, 0, sizeof(*st));
    if (name != NULL) {
        uint32_t n = (uint32_t)strlen(name);

        if (n >= sizeof(st->name)) {
            n = sizeof(st->name) - 1U;
        }
        memcpy(st->name, name, n);
        st->name[n] = '\0';
    }
    st->size = size;
}

static void ym_put_u8(const ym_io_t *io, uint8_t c)
{
    (void)io->write(io->ctx, &c, 1U);
}

/* 组包并发送：data 长度必须是 128 或 1024 */
static int ym_send_pkt(const ym_io_t *io, uint8_t seq, const uint8_t *data,
                       uint32_t len)
{
    uint16_t crc = ym_crc16(data, len);
    uint32_t total = len + 5U;
    int n;

    s_tx[0] = (len > YM_DATA_128) ? YM_STX : YM_SOH;
    s_tx[1] = seq;
    s_tx[2] = (uint8_t)(~seq);
    if (data != s_tx) {
        memcpy(&s_tx[3], data, len);
    }
    s_tx[len + 3U] = (uint8_t)(crc >> 8);
    s_tx[len + 4U] = (uint8_t)(crc & 0xFFU);
    n = io->write(io->ctx, s_tx, total);
    return (n == (int)total) ? YM_OK : YM_ERR_IO;
}

/*
 * 等待一个包头（SOH/STX/EOT/CAN），跳过噪声字节
 * （终端回显、上一行的残留字符等）。超时返回 -1。
 */
static int ym_wait_header(const ym_io_t *io, uint32_t tmo)
{
    uint32_t skip = 0U;

    for (;;) {
        uint8_t c;
        int n = io->read(io->ctx, &c, 1U, (skip == 0U) ? tmo : 20U);

        if (n <= 0) {
            return -1;
        }
        if (c == YM_SOH || c == YM_STX || c == YM_EOT || c == YM_CAN) {
            return (int)c;
        }
        if (++skip > 512U) {
            return -1;                      /* 噪声太多，放弃本轮 */
        }
    }
}

/* 读完整包体（seq/反码/数据/CRC）；返回 YM_OK 时 *seq_out 有效 */
static int ym_read_body(const ym_io_t *io, int hdr, uint8_t *seq_out,
                        uint8_t *data, uint32_t *dlen_out, uint32_t tmo)
{
    uint32_t len = (hdr == YM_STX) ? YM_DATA_1K : YM_DATA_128;
    uint8_t h[3];
    uint8_t crcb[2];
    uint32_t got = 0U;
    uint16_t crc;

    if (io->read(io->ctx, h, 2U, tmo) != 2) {
        return YM_ERR_TIMEOUT;              /* seq + 反码 */
    }
    if ((uint8_t)(h[0] ^ h[1]) != 0xFFU) {
        return YM_ERR_PROTO;
    }
    while (got < len) {
        int n = io->read(io->ctx, data + got, len - got, tmo);

        if (n <= 0) {
            return YM_ERR_TIMEOUT;
        }
        got += (uint32_t)n;
    }
    if (io->read(io->ctx, crcb, 2U, tmo) != 2) {
        return YM_ERR_TIMEOUT;
    }
    crc = (uint16_t)(((uint16_t)crcb[0] << 8) | (uint16_t)crcb[1]);
    if (crc != ym_crc16(data, len)) {
        return YM_ERR_CRC;
    }
    *seq_out = h[0];
    if (dlen_out != NULL) {
        *dlen_out = len;
    }
    return YM_OK;
}

/* 等一个应答字节：ACK=ok；NAK/'C'/其它=需要重发；CAN=对端取消 */
static int ym_wait_ack(const ym_io_t *io, uint32_t tmo)
{
    uint8_t c;
    int n = io->read(io->ctx, &c, 1U, tmo);

    if (n <= 0) {
        return YM_ERR_TIMEOUT;
    }
    if (c == YM_ACK) {
        return YM_OK;
    }
    if (c == YM_CAN) {
        return YM_ERR_CANCEL;
    }
    if (c == YM_NAK || c == YM_CRC_REQ) {
        return YM_ERR_PROTO;
    }
    return YM_ERR_PROTO;
}

/* 等对端的 'C'（CRC 模式握手） */
static bool ym_wait_crc_req(const ym_io_t *io, uint32_t budget_ms)
{
    uint32_t left = budget_ms;

    while (left > 0U) {
        uint8_t c;
        int n = io->read(io->ctx, &c, 1U, 1000U);

        if (n > 0) {
            if (c == YM_CRC_REQ) {
                return true;
            }
            continue;
        }
        if (n < 0) {
            return false;
        }
        left = (left > 1000U) ? (left - 1000U) : 0U;
    }
    return false;
}

/* ------------------------------ 发送 ------------------------------ */

int ym_send(const ym_io_t *io, const char *name, uint32_t size,
            ym_source_t rd, void *fh, const ym_opts_t *opts, ym_stat_t *st)
{
    ym_opts_t o = ym_opt(opts);
    uint32_t off = 0U;
    uint32_t seq = 1U;
    uint32_t blk_len;
    uint32_t tries;
    int rc;

    if (io == NULL || io->read == NULL || io->write == NULL ||
        name == NULL || rd == NULL) {
        return YM_ERR_PARAM;
    }
    ym_stat_init(st, name, size);

    /* 1. 等接收端发 'C' */
    if (!ym_wait_crc_req(io, o.handshake_ms)) {
        return YM_ERR_TIMEOUT;
    }

    /* 2. block0：文件名 + 十进制大小（128 字节包） */
    {
        char blk[YM_DATA_128];
        char num[12];
        uint32_t nlen = (uint32_t)strlen(name);
        uint32_t nl = 0U;
        uint32_t v = size;
        char tmp[12];
        uint32_t tl = 0U;

        if (nlen > 60U) {
            nlen = 60U;                     /* 名字过长截断，留出大小字段 */
        }
        memset(blk, 0, sizeof(blk));
        memcpy(blk, name, nlen);
        do {
            tmp[tl++] = (char)('0' + (v % 10U));
            v /= 10U;
        } while (v != 0U && tl < sizeof(tmp));
        while (tl > 0U) {
            num[nl++] = tmp[--tl];
        }
        num[nl] = '\0';
        memcpy(blk + nlen + 1U, num, nl + 1U);

        tries = 0U;
        for (;;) {
            rc = ym_send_pkt(io, 0U, (const uint8_t *)blk, YM_DATA_128);
            if (rc != YM_OK) {
                return rc;
            }
            rc = ym_wait_ack(io, o.timeout_ms);
            if (rc == YM_OK) {
                break;
            }
            if (rc == YM_ERR_CANCEL) {
                return rc;
            }
            if (++tries > o.max_retry) {
                return YM_ERR_TIMEOUT;
            }
        }
    }

    /*
     * 3. 标准 YMODEM：block0 被 ACK 之后，接收端会再发一个 'C' 表示"可以
     * 发数据了"。等它（超时也继续，兼容不发 'C' 的实现），否则这个字节会
     * 被后面的 ACK 等待当成"非 ACK"而误触发重传。
     */
    (void)ym_wait_crc_req(io, o.timeout_ms);

    /* 4. 数据块 */
    blk_len = o.use_1k ? YM_DATA_1K : YM_DATA_128;
    while (off < size) {
        uint32_t want = size - off;
        int n;

        if (want > blk_len) {
            want = blk_len;
        }
        memset(s_rx, YM_SUB, blk_len);      /* 尾部 0x1A 填充（YMODEM 约定） */
        n = rd(fh, s_rx, want);
        if (n <= 0) {
            return YM_ERR_IO;
        }
        want = (uint32_t)n;

        tries = 0U;
        for (;;) {
            rc = ym_send_pkt(io, (uint8_t)seq, s_rx, blk_len);
            if (rc != YM_OK) {
                return rc;
            }
            rc = ym_wait_ack(io, o.timeout_ms);
            if (rc == YM_OK) {
                break;
            }
            if (rc == YM_ERR_CANCEL) {
                return rc;
            }
            if (st != NULL) {
                st->retries++;
            }
            if (++tries > o.max_retry) {
                return YM_ERR_TIMEOUT;
            }
        }
        off += want;
        seq++;
        if (st != NULL) {
            st->bytes += want;
            st->blocks++;
        }
    }

    /* 4. EOT（对端可能先回 NAK 再等一次 EOT，这里重发到 ACK） */
    tries = 0U;
    for (;;) {
        ym_put_u8(io, YM_EOT);
        rc = ym_wait_ack(io, o.timeout_ms);
        if (rc == YM_OK) {
            break;
        }
        if (rc == YM_ERR_CANCEL) {
            return rc;
        }
        if (++tries > o.max_retry) {
            return YM_ERR_TIMEOUT;
        }
    }
    return YM_OK;
}

/* ------------------------------ 接收 ------------------------------ */

/* 从 block0 数据里解析 "name\0size\0" */
static int ym_parse_block0(const uint8_t *data, char *name, uint32_t cap,
                           uint32_t *size)
{
    uint32_t i = 0U;
    uint32_t n = 0U;
    uint32_t v = 0U;
    bool digits = false;

    if (data[0] == 0U) {
        return YM_ERR_PROTO;                /* 空 block0 = 批量结束（本实现不支持） */
    }
    while (i < YM_DATA_128 && data[i] != 0U && n + 1U < cap) {
        name[n++] = (char)data[i++];
    }
    name[n] = '\0';
    if (data[i] != 0U) {
        return YM_ERR_PARAM;
    }
    i++;                                    /* 跳过名字后的 0 */

    while (i < YM_DATA_128 && data[i] >= '0' && data[i] <= '9') {
        v = v * 10U + (uint32_t)(data[i] - '0');
        digits = true;
        i++;
    }
    if (!digits) {
        return YM_ERR_PROTO;
    }
    *size = v;
    return YM_OK;
}

int ym_recv(const ym_io_t *io, const ym_sink_t *sink,
            const ym_opts_t *opts, ym_stat_t *st)
{
    ym_opts_t o = ym_opt(opts);
    char name[64];
    uint32_t size = 0U;
    uint32_t off = 0U;
    uint8_t expect = 1U;
    uint32_t tries = 0U;
    uint32_t dlen = 0U;
    uint8_t seq = 0U;
    void *fh = NULL;
    bool eot = false;
    int hdr;
    int rc;

    if (io == NULL || io->read == NULL || io->write == NULL ||
        sink == NULL || sink->open == NULL || sink->write == NULL ||
        sink->close == NULL) {
        return YM_ERR_PARAM;
    }
    ym_stat_init(st, NULL, 0U);

    /* 1. 反复发 'C'，直到收到 block0 包头 */
    {
        uint32_t left = o.handshake_ms;

        hdr = -1;
        while (left > 0U) {
            ym_put_u8(io, YM_CRC_REQ);
            hdr = ym_wait_header(io, 1000U);
            if (hdr >= 0) {
                break;
            }
            left = (left > 1000U) ? (left - 1000U) : 0U;
        }
        if (hdr < 0) {
            return YM_ERR_TIMEOUT;
        }
        if (hdr == YM_EOT || hdr == YM_CAN) {
            return YM_ERR_PROTO;
        }
    }

    /* 2. block0：文件名 + 大小 */
    rc = ym_read_body(io, hdr, &seq, s_rx, &dlen, o.timeout_ms);
    if (rc != YM_OK) {
        ym_put_u8(io, YM_NAK);
        return rc;
    }
    if (seq != 0U) {
        ym_put_u8(io, YM_NAK);
        return YM_ERR_PROTO;
    }
    rc = ym_parse_block0(s_rx, name, sizeof(name), &size);
    if (rc != YM_OK) {
        ym_put_u8(io, YM_NAK);
        return rc;
    }
    ym_stat_init(st, name, size);
    if (sink->open(sink->ctx, name, size, &fh) != 0) {
        ym_put_u8(io, YM_CAN);
        ym_put_u8(io, YM_CAN);
        return YM_ERR_IO;
    }
    ym_put_u8(io, YM_ACK);
    ym_put_u8(io, YM_CRC_REQ);              /* 请求数据块 */

    /* 3. 数据块直到 EOT */
    while (!eot) {
        hdr = ym_wait_header(io, o.timeout_ms);
        if (hdr < 0) {
            ym_put_u8(io, YM_NAK);
            if (++tries > o.max_retry) {
                rc = YM_ERR_TIMEOUT;
                goto fail;
            }
            continue;
        }
        if (hdr == YM_CAN) {
            rc = YM_ERR_CANCEL;
            goto fail;
        }
        if (hdr == YM_EOT) {
            ym_put_u8(io, YM_ACK);
            eot = true;
            break;
        }
        rc = ym_read_body(io, hdr, &seq, s_rx, &dlen, o.timeout_ms);
        if (rc != YM_OK) {
            ym_put_u8(io, YM_NAK);
            if (++tries > o.max_retry) {
                goto fail;
            }
            continue;
        }
        if (seq == expect) {
            uint32_t remain = (st != NULL) ? (st->size - off) : dlen;
            uint32_t n = (dlen < remain) ? dlen : remain;

            if (n > 0U && sink->write(sink->ctx, fh, s_rx, n) != 0) {
                rc = YM_ERR_IO;
                ym_put_u8(io, YM_CAN);
                ym_put_u8(io, YM_CAN);
                goto fail;
            }
            off += n;
            expect++;
            tries = 0U;
            ym_put_u8(io, YM_ACK);
            if (st != NULL) {
                st->bytes = off;
                st->blocks++;
            }
        } else if (seq == (uint8_t)(expect - 1U)) {
            ym_put_u8(io, YM_ACK);          /* 重复包：重发 ACK，不重复写 */
        } else {
            ym_put_u8(io, YM_NAK);
        }
    }

    if (st != NULL) {
        st->bytes = off;
    }
    (void)sink->close(sink->ctx, fh, true);
    return YM_OK;

fail:
    (void)sink->close(sink->ctx, fh, false);
    return rc;
}
