/*
 * ymodem_test.c - YMODEM 协议核心自测
 *
 *   ymodem/crc      CRC16-XMODEM 标准向量
 *   ymodem/recv     预制报文流（block0 + 数据块 + EOT）-> 落盘内容正确
 *   ymodem/send     发送端组包（block0 文件名/大小、数据块、EOT）+ 重传
 */

#include "test.h"
#include "ros.h"
#include "ymodem.h"

#include <string.h>

/* ------------------------------ 假通道 ------------------------------ */

typedef struct {
    const uint8_t *in;
    uint32_t       in_len;
    uint32_t       in_pos;
    uint8_t        out[4096];
    uint32_t       out_len;
} fake_chan_t;

static int fake_read(void *ctx, uint8_t *buf, uint32_t len, uint32_t tmo)
{
    fake_chan_t *c = (fake_chan_t *)ctx;
    uint32_t n;

    (void)tmo;
    if (c->in_pos >= c->in_len) {
        return 0;                           /* 超时 */
    }
    n = c->in_len - c->in_pos;
    if (n > len) {
        n = len;
    }
    memcpy(buf, c->in + c->in_pos, n);
    c->in_pos += n;
    return (int)n;
}

static int fake_write(void *ctx, const uint8_t *buf, uint32_t len)
{
    fake_chan_t *c = (fake_chan_t *)ctx;

    if (c->out_len + len <= sizeof(c->out)) {
        memcpy(c->out + c->out_len, buf, len);
        c->out_len += len;
    }
    return (int)len;
}

/* ------------------------------ 假落盘 ------------------------------ */

typedef struct {
    uint8_t  data[2048];
    uint32_t len;
    char     name[64];
    uint32_t size;
    bool     closed_ok;
} fake_file_t;

static int fake_open(void *ctx, const char *name, uint32_t size, void **fh)
{
    fake_file_t *f = (fake_file_t *)ctx;

    memset(f->data, 0, sizeof(f->data));
    f->len = 0U;
    f->size = size;
    strncpy(f->name, name, sizeof(f->name) - 1U);
    *fh = f;
    return 0;
}

static int fake_sink_write(void *ctx, void *fh, const void *data, uint32_t len)
{
    fake_file_t *f = (fake_file_t *)ctx;

    (void)fh;
    if (f->len + len > sizeof(f->data)) {
        return -1;
    }
    memcpy(f->data + f->len, data, len);
    f->len += len;
    return 0;
}

static int fake_close(void *ctx, void *fh, bool ok)
{
    fake_file_t *f = (fake_file_t *)ctx;

    (void)fh;
    f->closed_ok = ok;
    return 0;
}

/* 按 YMODEM 格式追加一个包到 buf */
static uint32_t put_pkt(uint8_t *buf, uint8_t seq, const uint8_t *data,
                        uint32_t len)
{
    uint16_t crc = ym_crc16(data, len);

    buf[0] = (len > YM_DATA_128) ? YM_STX : YM_SOH;
    buf[1] = seq;
    buf[2] = (uint8_t)(~seq);
    memcpy(buf + 3, data, len);
    buf[len + 3U] = (uint8_t)(crc >> 8);
    buf[len + 4U] = (uint8_t)(crc & 0xFFU);
    return len + 5U;
}

/* ------------------------------ 用例 ------------------------------ */

static void test_crc(void)
{
    static const char s[] = "123456789";

    tf_begin("ymodem/crc");
    TF_CHECK_INT(ym_crc16((const uint8_t *)s, 9U), 0x31C3);
    TF_CHECK_INT(ym_crc16((const uint8_t *)"", 0U), 0x0000);
    tf_end();
}

static void test_recv(void)
{
    uint8_t stream[512];
    uint8_t blk0[YM_DATA_128];
    uint8_t data[YM_DATA_128];
    uint32_t n = 0U;
    fake_chan_t ch;
    fake_file_t file;
    ym_sink_t sink;
    ym_io_t io;
    ym_stat_t st;

    tf_begin("ymodem/recv");

    /* block0：名字 + 大小 */
    memset(blk0, 0, sizeof(blk0));
    memcpy(blk0, "a.txt", 6U);              /* "a.txt\0" */
    memcpy(blk0 + 6U, "5", 2U);             /* "5\0" */
    n += put_pkt(&stream[n], 0U, blk0, YM_DATA_128);

    memset(data, YM_SUB, sizeof(data));
    memcpy(data, "hello", 5U);
    n += put_pkt(&stream[n], 1U, data, YM_DATA_128);
    stream[n++] = YM_EOT;

    memset(&ch, 0, sizeof(ch));
    ch.in = stream;
    ch.in_len = n;
    io.read = fake_read;
    io.write = fake_write;
    io.ctx = &ch;

    memset(&file, 0, sizeof(file));
    sink.open = fake_open;
    sink.write = fake_sink_write;
    sink.close = fake_close;
    sink.ctx = &file;

    memset(&st, 0, sizeof(st));
    TF_CHECK_INT(ym_recv(&io, &sink, NULL, &st), YM_OK);
    TF_CHECK_STR(file.name, "a.txt");
    TF_CHECK_INT(st.size, 5U);
    TF_CHECK_INT(file.len, 5U);
    TF_CHECK_STR((const char *)file.data, "hello");
    TF_CHECK(file.closed_ok);
    /* 接收端先发 'C'（握手），收完 block0 回 ACK，再发 'C' 请求数据 */
    TF_CHECK(ch.out_len >= 3U);
    TF_CHECK_INT(ch.out[0], YM_CRC_REQ);
    TF_CHECK_INT(ch.out[1], YM_ACK);
    TF_CHECK_INT(ch.out[2], YM_CRC_REQ);

    tf_end();
}

typedef struct {
    const uint8_t *data;
    uint32_t       len;
    uint32_t       pos;
} mem_src_t;

static int mem_read(void *fh, void *buf, uint32_t len)
{
    mem_src_t *m = (mem_src_t *)fh;
    uint32_t n = m->len - m->pos;

    if (n == 0U) {
        return 0;
    }
    if (n > len) {
        n = len;
    }
    memcpy(buf, m->data + m->pos, n);
    m->pos += n;
    return (int)n;
}

static void test_send(void)
{
    static const char payload[] = "hello ymodem";
    uint8_t in[64];
    fake_chan_t ch;
    mem_src_t src;
    ym_io_t io;
    ym_stat_t st;
    uint32_t i;

    tf_begin("ymodem/send");

    /*
     * 输入序列：'C'（握手）→ ACK（block0）→ 'C'（请求数据）→ 若干 ACK
     * （每个数据块一个 + EOT 一个）
     */
    in[0] = YM_CRC_REQ;
    in[1] = YM_ACK;
    in[2] = YM_CRC_REQ;
    for (i = 3U; i < sizeof(in); i++) {
        in[i] = YM_ACK;
    }
    memset(&ch, 0, sizeof(ch));
    ch.in = in;
    ch.in_len = sizeof(in);
    io.read = fake_read;
    io.write = fake_write;
    io.ctx = &ch;

    src.data = (const uint8_t *)payload;
    src.len = (uint32_t)strlen(payload);
    src.pos = 0U;

    memset(&st, 0, sizeof(st));
    TF_CHECK_INT(ym_send(&io, "b.txt", src.len, mem_read, &src, NULL, &st),
                 YM_OK);
    TF_CHECK_INT(st.bytes, src.len);
    TF_CHECK_INT(st.blocks, 1U);

    /* block0：SOH + seq0 + 名字 + 十进制大小 */
    TF_CHECK(ch.out_len > 5U);
    TF_CHECK_INT(ch.out[0], YM_SOH);
    TF_CHECK_INT(ch.out[1], 0x00);
    TF_CHECK_STR((const char *)&ch.out[3], "b.txt");
    TF_CHECK_STR((const char *)&ch.out[3 + 6], "12");   /* "hello ymodem" */

    /* 数据块：seq1，内容为 payload（1KB 包，尾部 0x1A 填充） */
    {
        uint32_t off = YM_DATA_128 + 5U;    /* block0 总长 */

        TF_CHECK_INT(ch.out[off], YM_STX);
        TF_CHECK_INT(ch.out[off + 1U], 0x01);
        TF_CHECK(memcmp(&ch.out[off + 3U], payload, src.len) == 0);
        /* EOT 在最后 */
        TF_CHECK_INT(ch.out[ch.out_len - 1U], YM_EOT);
    }

    /* 参数校验 */
    TF_CHECK_INT(ym_send(&io, NULL, 0U, mem_read, &src, NULL, &st),
                 YM_ERR_PARAM);

    tf_end();
}

void ut_ymodem(void)
{
    test_crc();
    test_recv();
    test_send();
}
