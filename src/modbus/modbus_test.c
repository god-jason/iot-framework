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
    uint32_t last_timeout_ms;      /* 最近一次 stream_read 传入的超时 */
} mock_io_t;

static int mock_read(stream_t *s, void *buf, uint32_t len,
                     uint32_t timeout_ms)
{
    mock_io_t *m = (mock_io_t *)s->user;
    uint32_t n;

    if (m == NULL || buf == NULL) {
        return -1;
    }
    m->last_timeout_ms = timeout_ms;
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
}

/* 构造 RTU 请求：slave+fc+addr+字段+CRC。单点写把 value 放在 qty 参数。 */
static uint32_t build_req(uint8_t slave, uint8_t fc, uint16_t addr, uint16_t qty,
                          const uint8_t *data, uint16_t data_len, uint8_t *adu)
{
    uint32_t n = 0;
    uint16_t crc;

    adu[n++] = slave;
    adu[n++] = fc;
    adu[n++] = (uint8_t)(addr >> 8);
    adu[n++] = (uint8_t)addr;
    if (fc == MODBUS_FC_WRITE_SINGLE_COIL || fc == MODBUS_FC_WRITE_SINGLE_REG) {
        adu[n++] = (uint8_t)(qty >> 8);
        adu[n++] = (uint8_t)qty;
    } else {
        adu[n++] = (uint8_t)(qty >> 8);
        adu[n++] = (uint8_t)qty;
        if (fc == MODBUS_FC_WRITE_MULTI_COILS ||
            fc == MODBUS_FC_WRITE_MULTI_REGS) {
            adu[n++] = (uint8_t)data_len;
            if (data_len > 0U) {
                memcpy(&adu[n], data, data_len);
                n += data_len;
            }
        }
    }
    crc = modbus_crc16(adu, n);
    adu[n++] = (uint8_t)(crc & 0xFF);
    adu[n++] = (uint8_t)(crc >> 8);
    return n;
}

typedef struct {
    uint16_t regs[4];
    uint16_t w_addr;
    uint16_t w_qty;
    uint16_t w_vals[4];
} slave_mock_t;

static int sm_read_holding(uint16_t addr, uint16_t qty, uint16_t *regs,
                           void *user)
{
    slave_mock_t *m = (slave_mock_t *)user;
    uint16_t i;

    (void)addr;
    if (qty > 4U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        regs[i] = m->regs[i];
    }
    return 0;
}

static int sm_write_regs(uint16_t addr, const uint16_t *regs, uint16_t qty,
                         void *user)
{
    slave_mock_t *m = (slave_mock_t *)user;
    uint16_t i;

    m->w_addr = addr;
    m->w_qty = qty;
    for (i = 0U; i < qty && i < 4U; i++) {
        m->w_vals[i] = regs[i];
    }
    return 0;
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
        TF_CHECK_INT(m.last_timeout_ms, 100U);  /* 读帧用响应超时 */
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
        TF_CHECK_INT(m.last_timeout_ms, 4U);    /* 后续字节用帧间隔 */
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

    /* ---------------- CRC 已知向量 ---------------- */
    {
        static const uint8_t vec[6] = { 0x01, 0x03, 0x00, 0x00, 0x00, 0x01 };

        TF_CHECK_INT(modbus_crc16(vec, 6U), 0x0A84);
    }

    /* ---------------- 从站 FC03 ---------------- */
    {
        slave_mock_t m;
        modbus_slave_if_t iface;
        uint8_t req[16];
        uint8_t rsp[64];
        uint32_t n;
        uint32_t out_len = 0U;
        uint16_t crc;

        memset(&m, 0, sizeof(m));
        m.regs[0] = 0x1234U;
        m.regs[1] = 0x5678U;
        memset(&iface, 0, sizeof(iface));
        iface.read_holding = sm_read_holding;
        iface.write_regs = sm_write_regs;
        iface.user = &m;

        n = build_req(1U, MODBUS_FC_READ_HOLDING_REGS, 0x0000U, 2U,
                      NULL, 0U, req);
        TF_CHECK_INT(modbus_slave_process(MODBUS_RTU, 1U, &iface, req, n,
                                          rsp, sizeof(rsp), &out_len), 0);
        TF_CHECK_INT((int)out_len, 9);
        TF_CHECK_INT(rsp[0], 1);
        TF_CHECK_INT(rsp[1], MODBUS_FC_READ_HOLDING_REGS);
        TF_CHECK_INT(rsp[2], 4);
        TF_CHECK_INT(modbus_get_be16(&rsp[3]), 0x1234);
        TF_CHECK_INT(modbus_get_be16(&rsp[5]), 0x5678);
        crc = modbus_crc16(rsp, out_len - 2U);
        TF_CHECK_INT(rsp[out_len - 2U], (int)(crc & 0xFFU));
        TF_CHECK_INT(rsp[out_len - 1U], (int)(crc >> 8));
    }

    /* ---------------- 从站 FC06 / FC10 ---------------- */
    {
        slave_mock_t m;
        modbus_slave_if_t iface;
        uint8_t req[32];
        uint8_t rsp[64];
        const uint8_t w2[4] = { 0x00, 0x01, 0x00, 0x02 };
        uint32_t n;
        uint32_t out_len = 0U;

        memset(&m, 0, sizeof(m));
        memset(&iface, 0, sizeof(iface));
        iface.read_holding = sm_read_holding;
        iface.write_regs = sm_write_regs;
        iface.user = &m;

        /* FC06：写单个寄存器 0x002A */
        n = build_req(1U, MODBUS_FC_WRITE_SINGLE_REG, 0x0010U, 0x002AU,
                      NULL, 0U, req);
        TF_CHECK_INT(modbus_slave_process(MODBUS_RTU, 1U, &iface, req, n,
                                          rsp, sizeof(rsp), &out_len), 0);
        TF_CHECK_INT((int)out_len, 8);
        TF_CHECK_INT(m.w_addr, 0x0010);
        TF_CHECK_INT(m.w_qty, 1);
        TF_CHECK_INT(m.w_vals[0], 0x002A);

        /* FC10：写 2 个寄存器 */
        n = build_req(1U, MODBUS_FC_WRITE_MULTI_REGS, 0x0020U, 2U,
                      w2, sizeof(w2), req);
        TF_CHECK_INT(modbus_slave_process(MODBUS_RTU, 1U, &iface, req, n,
                                          rsp, sizeof(rsp), &out_len), 0);
        TF_CHECK_INT((int)out_len, 8);
        TF_CHECK_INT(m.w_addr, 0x0020);
        TF_CHECK_INT(m.w_qty, 2);
        TF_CHECK_INT(m.w_vals[0], 1);
        TF_CHECK_INT(m.w_vals[1], 2);
        TF_CHECK_INT(rsp[1], MODBUS_FC_WRITE_MULTI_REGS);
        TF_CHECK_INT(modbus_get_be16(&rsp[2]), 0x0020);
        TF_CHECK_INT(modbus_get_be16(&rsp[4]), 2);
    }

    /* ---------------- 从站：坏 CRC / 非本机地址 ---------------- */
    {
        slave_mock_t m;
        modbus_slave_if_t iface;
        uint8_t req[16];
        uint8_t rsp[32];
        uint32_t n;
        uint32_t out_len = 0U;

        memset(&m, 0, sizeof(m));
        memset(&iface, 0, sizeof(iface));
        iface.read_holding = sm_read_holding;
        iface.user = &m;

        n = build_req(1U, MODBUS_FC_READ_HOLDING_REGS, 0U, 1U, NULL, 0U, req);
        req[n - 1U] ^= 0xFFU;
        TF_CHECK_INT(modbus_slave_process(MODBUS_RTU, 1U, &iface, req, n,
                                          rsp, sizeof(rsp), &out_len), -1);

        n = build_req(2U, MODBUS_FC_READ_HOLDING_REGS, 0U, 1U, NULL, 0U, req);
        TF_CHECK_INT(modbus_slave_process(MODBUS_RTU, 1U, &iface, req, n,
                                          rsp, sizeof(rsp), &out_len), -1);
    }

    /* ---------------- 主站事务（RTU） ---------------- */
    {
        modbus_master_t master;
        mock_io_t m;
        stream_t io;
        uint8_t rsp[9] = { 0x01, 0x03, 0x04, 0x00, 0x01, 0x00, 0x02,
                           0x00, 0x00 };
        uint16_t regs[2] = { 0, 0 };
        uint16_t crc;

        crc = modbus_crc16(rsp, 7U);
        rsp[7] = (uint8_t)(crc & 0xFFU);
        rsp[8] = (uint8_t)(crc >> 8);
        mock_init(&m, &io, rsp, sizeof(rsp));

        memset(&master, 0, sizeof(master));
        TF_CHECK_INT(modbus_master_init(&master, MODBUS_RTU, 1U, &io, 100U), 0);
        TF_CHECK_INT(modbus_master_read_holding(&master, 0U, 2U, regs), 0);
        TF_CHECK_INT(regs[0], 0x0001);
        TF_CHECK_INT(regs[1], 0x0002);
        TF_CHECK_INT(m.tx_len, 8);
        TF_CHECK_INT(m.tx[0], 1);
        TF_CHECK_INT(m.tx[1], MODBUS_FC_READ_HOLDING_REGS);
    }

    /* ---------------- 映射式从站 ---------------- */
    {
        modbus_slave_t s;
        uint16_t data[4] = { 0x1111U, 0x2222U, 0x3333U, 0x4444U };
        uint8_t req[16];
        uint8_t rsp[64];
        uint32_t n;
        uint32_t out_len = 0U;

        modbus_slave_register_init(&s, 1U, MODBUS_RTU);
        TF_CHECK_INT(modbus_slave_map_regs(&s, 0x0000U, data, 4U,
                                           MODBUS_REG_HOLDING), 0);
        n = build_req(1U, MODBUS_FC_READ_HOLDING_REGS, 0x0001U, 2U,
                      NULL, 0U, req);
        TF_CHECK_INT(modbus_slave_poll(&s, req, n, rsp, sizeof(rsp),
                                       &out_len), 0);
        TF_CHECK_INT((int)out_len, 9);
        TF_CHECK_INT(modbus_get_be16(&rsp[3]), 0x2222);
        TF_CHECK_INT(modbus_get_be16(&rsp[5]), 0x3333);

        n = build_req(1U, MODBUS_FC_WRITE_SINGLE_REG, 0x0002U, 0xABCDU,
                      NULL, 0U, req);
        TF_CHECK_INT(modbus_slave_poll(&s, req, n, rsp, sizeof(rsp),
                                       &out_len), 0);
        TF_CHECK_INT(data[2], 0xABCD);
        vec_deinit(&s.ranges);
    }

    tf_end();
}
