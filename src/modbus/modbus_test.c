/*
 * modbus_test.c - Modbus 流式定帧单元测试
 *
 * 用脚本化的内存流验证 modbus_read_frame / modbus_write_frame：
 *   - TCP：按 MBAP 长度域拼出一整帧；
 *   - RTU：读首字节后按字节间隔（读不到数据即帧尾）截断；
 *   - 写帧：字节原样落到流里。
 */

#include "test.h"
#include "modbus.h"

#include <string.h>

/* 脚本化字节流：先给 rx 数据，读尽后返回 0（模拟本轮无数据） */
typedef struct {
    uint8_t  rx[64];
    uint32_t rx_len;
    uint32_t rx_pos;
    uint8_t  tx[64];
    uint32_t tx_len;
    uint32_t timeout_ms;
} mock_io_t;

static int mock_read(stream_t *s, void *buf, uint32_t len)
{
    mock_io_t *m = (mock_io_t *)s->user;
    uint32_t n;

    if (m == NULL || buf == NULL) {
        return -1;
    }
    n = m->rx_len - m->rx_pos;
    if (n == 0U) {
        return 0;                          /* 无数据：等价于本轮超时 */
    }
    if (n > len) {
        n = len;
    }
    memcpy(buf, &m->rx[m->rx_pos], n);
    m->rx_pos += n;
    return (int)n;
}

static int mock_write(stream_t *s, const void *buf, uint32_t len)
{
    mock_io_t *m = (mock_io_t *)s->user;

    if (m == NULL || buf == NULL) {
        return -1;
    }
    if (m->tx_len + len > sizeof(m->tx)) {
        return -1;
    }
    memcpy(&m->tx[m->tx_len], buf, len);
    m->tx_len += len;
    return (int)len;
}

static int mock_set_timeout(stream_t *s, uint32_t timeout_ms)
{
    mock_io_t *m = (mock_io_t *)s->user;

    if (m == NULL) {
        return -1;
    }
    m->timeout_ms = timeout_ms;
    return 0;
}

static void mock_init(mock_io_t *m, stream_t *io, const uint8_t *data,
                      uint32_t len)
{
    memset(m, 0, sizeof(*m));
    if (data != NULL && len > 0U) {
        memcpy(m->rx, data, len);
        m->rx_len = len;
    }
    memset(io, 0, sizeof(*io));
    io->read = mock_read;
    io->write = mock_write;
    io->close = NULL;
    io->user = m;
    io->set_timeout = mock_set_timeout;
}

void ut_modbus(void)
{
    tf_begin("modbus/流式定帧");

    /* ---------------- TCP：按 MBAP 长度域组帧 ---------------- */
    {
        mock_io_t m;
        stream_t io;
        uint8_t frame[8] = { 0x00, 0x01, 0x00, 0x00, 0x00, 0x02, 0x01, 0x03 };
        uint8_t rx[32];
        uint32_t len = 0U;

        mock_init(&m, &io, frame, sizeof(frame));
        TF_CHECK_INT(modbus_read_frame(MODBUS_TCP, &io, rx, sizeof(rx), &len,
                                       100U, 4U), 0);
        TF_CHECK_INT(len, sizeof(frame));
        TF_CHECK(memcmp(rx, frame, sizeof(frame)) == 0);
        TF_CHECK_INT(m.timeout_ms, 100U);        /* 读帧用响应超时 */
    }

    /* ---------------- RTU：读不到后续字节即帧尾 ---------------- */
    {
        mock_io_t m;
        stream_t io;
        uint8_t frame[5] = { 0x01, 0x03, 0x02, 0x00, 0x2A };
        uint8_t rx[32];
        uint32_t len = 0U;

        mock_init(&m, &io, frame, sizeof(frame));
        TF_CHECK_INT(modbus_read_frame(MODBUS_RTU, &io, rx, sizeof(rx), &len,
                                       100U, 4U), 0);
        TF_CHECK_INT(len, sizeof(frame));
        TF_CHECK(memcmp(rx, frame, sizeof(frame)) == 0);
        TF_CHECK_INT(m.timeout_ms, 100U);        /* 帧尾后恢复响应超时 */
    }

    /* ---------------- RTU：帧长不足 ---------------- */
    {
        mock_io_t m;
        stream_t io;
        uint8_t frame[2] = { 0x01, 0x03 };
        uint8_t rx[32];
        uint32_t len = 0U;

        mock_init(&m, &io, frame, sizeof(frame));
        TF_CHECK_INT(modbus_read_frame(MODBUS_RTU, &io, rx, sizeof(rx), &len,
                                       100U, 4U), MODBUS_ERR_FRAME);
    }

    /* ---------------- 写帧：字节原样落到流里 ---------------- */
    {
        mock_io_t m;
        stream_t io;
        uint8_t adu[6] = { 0x01, 0x03, 0x00, 0x00, 0x00, 0x01 };

        mock_init(&m, &io, NULL, 0U);
        TF_CHECK_INT(modbus_write_frame(&io, adu, sizeof(adu)),
                     (int)sizeof(adu));
        TF_CHECK_INT(m.tx_len, sizeof(adu));
        TF_CHECK(memcmp(m.tx, adu, sizeof(adu)) == 0);
    }

    /* ---------------- 参数非法 ---------------- */
    {
        uint8_t rx[8];
        uint32_t len = 0U;

        TF_CHECK_INT(modbus_read_frame(MODBUS_TCP, NULL, rx, sizeof(rx), &len,
                                       100U, 4U), MODBUS_ERR_PARAM);
        TF_CHECK_INT(modbus_write_frame(NULL, rx, sizeof(rx)),
                     MODBUS_ERR_PARAM);
    }

    tf_end();
}
