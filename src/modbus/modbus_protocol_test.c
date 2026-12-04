/*
 * modbus_protocol_test.c - Modbus 协议适配（protocol_t）单元测试
 *
 * 用脚本化字节流验证：
 *   - 注册后 protocol_find("modbus") 可用，create 读 config 的从站地址；
 *   - read 按 THING_REG_* 选功能码、返回字节数、请求帧正确；
 *   - write 走 FC06 / FC10，线圈区返回 NOTSUP；
 *   - decode/encode 与物模型互转；
 *   - destroy 释放上下文。
 */

#include "test.h"
#include "modbus.h"
#include "modbus_protocol.h"
#include "protocol.h"
#include "thing.h"
#include "var.h"

#include <string.h>

/* ---------------- 脚本化字节流 ---------------- */

typedef struct {
    uint8_t  rx[64];
    uint32_t rx_len;
    uint32_t rx_pos;
    uint8_t  tx[64];
    uint32_t tx_len;
} mb_io_t;

static int mb_io_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    mb_io_t *m = (mb_io_t *)s->user;
    uint32_t n;

    (void)timeout_ms;
    if (m == NULL || buf == NULL || len == 0U) {
        return -1;
    }
    n = m->rx_len - m->rx_pos;
    if (n == 0U) {
        return 0;                          /* 无数据：本帧结束 */
    }
    if (n > len) {
        n = len;
    }
    memcpy(buf, &m->rx[m->rx_pos], n);
    m->rx_pos += n;
    return (int)n;
}

static int mb_io_write(stream_t *s, const void *buf, uint32_t len)
{
    mb_io_t *m = (mb_io_t *)s->user;

    if (m == NULL || buf == NULL || m->tx_len + len > sizeof(m->tx)) {
        return -1;
    }
    memcpy(&m->tx[m->tx_len], buf, len);
    m->tx_len += len;
    return (int)len;
}

static void mb_io_init(mb_io_t *m, stream_t *io, const uint8_t *rx, uint32_t rx_len)
{
    memset(m, 0, sizeof(*m));
    if (rx != NULL && rx_len > 0U) {
        memcpy(m->rx, rx, rx_len);
        m->rx_len = rx_len;
    }
    memset(io, 0, sizeof(*io));
    io->read = mb_io_read;
    io->write = mb_io_write;
    io->user = m;
}

/* 构造读响应：slave + fc + 字节数 + 数据 + CRC */
static uint32_t build_read_rsp(uint8_t slave, uint8_t fc, const uint8_t *data,
                               uint8_t len, uint8_t *adu)
{
    uint32_t n = 0U;
    uint16_t crc;

    adu[n++] = slave;
    adu[n++] = fc;
    adu[n++] = len;
    if (len > 0U && data != NULL) {
        memcpy(&adu[n], data, len);
        n += len;
    }
    crc = modbus_crc16(adu, n);
    adu[n++] = (uint8_t)(crc & 0xFF);
    adu[n++] = (uint8_t)(crc >> 8);
    return n;
}

/* 构造写回显：slave + fc + addr + value/qty + CRC */
static uint32_t build_echo_rsp(uint8_t slave, uint8_t fc, uint16_t addr,
                               uint16_t val, uint8_t *adu)
{
    uint32_t n = 0U;
    uint16_t crc;

    adu[n++] = slave;
    adu[n++] = fc;
    adu[n++] = (uint8_t)(addr >> 8);
    adu[n++] = (uint8_t)addr;
    adu[n++] = (uint8_t)(val >> 8);
    adu[n++] = (uint8_t)val;
    crc = modbus_crc16(adu, n);
    adu[n++] = (uint8_t)(crc & 0xFF);
    adu[n++] = (uint8_t)(crc >> 8);
    return n;
}

/* ---------------- 测试入口 ---------------- */

void ut_modbus_protocol(void)
{
    const protocol_t *p = modbus_protocol();
    mb_io_t m;
    stream_t io;
    uint8_t rsp[32];
    uint32_t rsp_len;
    void *ctx;

    /* ---------------- 注册 ---------------- */
    tf_begin("modbus/协议注册");

    TF_CHECK_INT(modbus_protocol_register(), PROTOCOL_OK);
    TF_CHECK(p == protocol_find("modbus"));
    TF_CHECK_STR(p->name, "modbus");
    TF_CHECK(p->create != NULL && p->read != NULL && p->write != NULL);
    TF_CHECK(p->decode != NULL && p->encode != NULL && p->destroy != NULL);

    tf_end();

    /* ---------------- 读：FC03 保持寄存器 ---------------- */
    tf_begin("modbus/协议读");

    {
        uint8_t data[4] = { 0x00, 0xFF, 0x02, 0x6C };      /* 255 / 620 */
        uint16_t regs[4] = { 0U, 0U, 0U, 0U };
        uint16_t n = 0U;
        var_t cfg;

        rsp_len = build_read_rsp(1U, MODBUS_FC_READ_HOLDING_REGS, data, 4U, rsp);
        mb_io_init(&m, &io, rsp, rsp_len);

        /* config 指定从站地址 2 */
        TF_CHECK(var_object_new(&cfg) != NULL);
        (void)var_object_put_int32(&cfg, "address", 2);
        ctx = p->create(&io, &cfg);
        var_free(&cfg);
        TF_CHECK(ctx != NULL);

        TF_CHECK_INT(protocol_read(p, ctx, 0U, THING_REG_HOLDING, 2U, regs, &n),
                     PROTOCOL_OK);
        TF_CHECK_INT(n, 4U);                               /* 2 寄存器 = 4 字节 */
        TF_CHECK_INT(regs[0], 255);
        TF_CHECK_INT(regs[1], 620);

        /* 请求帧：slave(2) + FC03 + addr(0) + qty(2) + CRC */
        TF_CHECK_INT(m.tx_len, 8U);
        TF_CHECK_INT(m.tx[0], 2U);
        TF_CHECK_INT(m.tx[1], MODBUS_FC_READ_HOLDING_REGS);
        TF_CHECK_INT(m.tx[2], 0U);
        TF_CHECK_INT(m.tx[3], 0U);
        TF_CHECK_INT(m.tx[4], 0U);
        TF_CHECK_INT(m.tx[5], 2U);

        /* 线圈读：FC01，字节数 = ceil(qty/8) */
        {
            uint8_t bits_data[1] = { 0x05 };               /* 位0/2 置 1 */
            uint8_t bits[2] = { 0U, 0U };

            rsp_len = build_read_rsp(2U, MODBUS_FC_READ_COILS, bits_data, 1U, rsp);
            mb_io_init(&m, &io, rsp, rsp_len);
            TF_CHECK_INT(protocol_read(p, ctx, 3U, THING_REG_COIL, 3U, bits, &n),
                         PROTOCOL_OK);
            TF_CHECK_INT(n, 1U);
            TF_CHECK_INT(bits[0], 0x05);
            TF_CHECK_INT(m.tx[1], MODBUS_FC_READ_COILS);
            TF_CHECK_INT(m.tx[4], 0U);
            TF_CHECK_INT(m.tx[5], 3U);
        }

        /* 区类型非法 */
        TF_CHECK_INT(protocol_read(p, ctx, 0U, 0U, 1U, regs, &n),
                     PROTOCOL_ERR_PARAM);

        protocol_destroy(p, ctx);
    }

    tf_end();

    /* ---------------- 写：FC06 / FC10 ---------------- */
    tf_begin("modbus/协议写");

    {
        uint16_t vals[2] = { 0x1234U, 0x5678U };
        uint16_t len;

        /* FC10 多写：回显 addr + qty */
        rsp_len = build_echo_rsp(1U, MODBUS_FC_WRITE_MULTI_REGS, 10U, 2U, rsp);
        mb_io_init(&m, &io, rsp, rsp_len);
        ctx = p->create(&io, NULL);
        TF_CHECK(ctx != NULL);

        len = 4U;
        TF_CHECK_INT(protocol_write(p, ctx, 10U, THING_REG_HOLDING, vals, &len),
                     PROTOCOL_OK);
        TF_CHECK_INT(len, 4U);
        TF_CHECK_INT(m.tx[1], MODBUS_FC_WRITE_MULTI_REGS);
        TF_CHECK_INT(m.tx[2], 0U);
        TF_CHECK_INT(m.tx[3], 10U);
        TF_CHECK_INT(m.tx[4], 0U);
        TF_CHECK_INT(m.tx[5], 2U);
        TF_CHECK_INT(m.tx[7], 0x12);                       /* 大端 0x1234 */
        TF_CHECK_INT(m.tx[8], 0x34);

        /* FC06 单写：回显 addr + value */
        rsp_len = build_echo_rsp(1U, MODBUS_FC_WRITE_SINGLE_REG, 20U, 0x1234U, rsp);
        mb_io_init(&m, &io, rsp, rsp_len);
        len = 2U;
        TF_CHECK_INT(protocol_write(p, ctx, 20U, THING_REG_HOLDING, vals, &len),
                     PROTOCOL_OK);
        TF_CHECK_INT(len, 2U);
        TF_CHECK_INT(m.tx[1], MODBUS_FC_WRITE_SINGLE_REG);
        TF_CHECK_INT(m.tx[3], 20U);
        TF_CHECK_INT(m.tx[4], 0x12);
        TF_CHECK_INT(m.tx[5], 0x34);

        /* 线圈/输入区不支持写 */
        len = 2U;
        TF_CHECK_INT(protocol_write(p, ctx, 0U, THING_REG_COIL, vals, &len),
                     PROTOCOL_ERR_NOTSUP);
        TF_CHECK_INT(protocol_write(p, ctx, 0U, THING_REG_INPUT, vals, &len),
                     PROTOCOL_ERR_NOTSUP);

        /* 参数校验 */
        TF_CHECK_INT(protocol_write(p, ctx, 0U, THING_REG_HOLDING, NULL, &len),
                     PROTOCOL_ERR_PARAM);
        len = 1U;
        TF_CHECK_INT(protocol_write(p, ctx, 0U, THING_REG_HOLDING, vals, &len),
                     PROTOCOL_ERR_PARAM);

        protocol_destroy(p, ctx);
    }

    tf_end();

    /* ---------------- 编解码：寄存器镜像 <-> var ---------------- */
    tf_begin("modbus/协议编解码");

    {
        static const char MODEL[] =
            "{\"id\":\"m1\",\"protocol\":\"modbus\",\"properties\":["
            "{\"key\":\"temperature\",\"register_type\":\"holding_register\","
            "\"address\":0,\"format\":\"int16\",\"rate\":0.1},"
            "{\"key\":\"voltage\",\"register_type\":\"holding_register\","
            "\"address\":1,\"format\":\"float32\",\"little_endian\":1}"
            "]}";
        thing_model_t model;
        uint16_t regs[4] = { 255U, 0x6666U, 0x436CU, 0U };  /* 25.5C / 236.4V */
        uint16_t out[4] = { 0U, 0U, 0U, 0U };
        uint16_t len = 8U;
        var_t obj;

        memset(&model, 0, sizeof(model));
        TF_CHECK_INT(thing_model_from_json_text(&model, "m1", MODEL), 0);

        TF_CHECK(var_object_new(&obj) != NULL);
        TF_CHECK_INT(protocol_decode(p, NULL, &model, regs, 3U * 2U, &obj),
                     PROTOCOL_OK);
        TF_CHECK_NEAR(var_object_get(&obj, "temperature")->value.f32, 25.5f, 0.01f);
        TF_CHECK_NEAR(var_object_get(&obj, "voltage")->value.f32, 236.4f, 0.05f);

        /* 编码回寄存器镜像 */
        TF_CHECK_INT(protocol_encode(p, NULL, &model, &obj, out, &len),
                     PROTOCOL_OK);
        TF_CHECK_INT(len, 6U);                             /* 3 个寄存器 */
        TF_CHECK_INT(out[0], 255U);
        TF_CHECK_INT(out[1], 0x6666U);
        TF_CHECK_INT(out[2], 0x436CU);

        /* 参数校验 */
        TF_CHECK_INT(protocol_decode(p, NULL, NULL, regs, 6U, &obj),
                     PROTOCOL_ERR_PARAM);
        TF_CHECK_INT(protocol_encode(p, NULL, &model, &obj, NULL, &len),
                     PROTOCOL_ERR_PARAM);

        var_free(&obj);
        STRUCT_FREE(thing_model_t, &model);
    }

    tf_end();
}
