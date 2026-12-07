/*
 * modbus_server_test.c - Modbus 服务端（从站）单元测试
 *
 * 覆盖：
 *   - 实例生命周期、地址与统计；
 *   - FC01/02/03/04 读（映射数组 + 回调区间）；
 *   - FC05/06/0F/10 写（回显、落表、越界/非法值异常）；
 *   - 错包：CRC 错、帧过短、非本机地址、非法功能码、输出容量不足；
 *   - 广播（地址 0）：执行写但不回复；
 *   - tick 组帧：整帧到达、半包 + 静默后成帧、两帧粘连按坏帧丢弃；
 *   - 区间管理：注册/注销/查找/参数校验。
 */

#include "test.h"
#include "modbus_server.h"

#include <string.h>

/* ============================== 夹具 ============================== */

static uint16_t s_hold[8];       /* HR0..7 */
static uint16_t s_input[4];      /* IR0..3 */
static uint8_t  s_coil[8];       /* CO0..7 */
static uint8_t  s_disc[4];       /* DI0..3 */

/* 回调区间（HR 0x20..0x23） */
static uint16_t s_shadow[4];
static int      s_cb_calls;
static int      s_cb_read_fail;

static void fixture_reset(void)
{
    uint32_t i;

    for (i = 0U; i < 8U; i++) {
        s_hold[i] = (uint16_t)(i + 1U);          /* 1..8 */
    }
    for (i = 0U; i < 4U; i++) {
        s_input[i] = (uint16_t)(0x10U + i);      /* 0x10..0x13 */
        s_shadow[i] = (uint16_t)(0x100U + i);    /* 0x100..0x103 */
    }
    memset(s_coil, 0, sizeof(s_coil));
    s_coil[0] = 1U;
    s_coil[2] = 1U;                              /* 0b00000101 */
    memset(s_disc, 0, sizeof(s_disc));
    s_disc[1] = 1U;
    s_cb_calls = 0;
    s_cb_read_fail = 0;
}

static int cb_read(uint16_t addr, uint16_t *values, uint16_t qty, void *user)
{
    uint16_t i;

    (void)user;
    s_cb_calls++;
    if (s_cb_read_fail != 0) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        values[i] = s_shadow[(uint32_t)(addr - 0x20U) + i];
    }
    return 0;
}

static int cb_write(uint16_t addr, const uint16_t *values, uint16_t qty, void *user)
{
    uint16_t i;

    (void)user;
    s_cb_calls++;
    for (i = 0U; i < qty; i++) {
        s_shadow[(uint32_t)(addr - 0x20U) + i] = values[i];
    }
    return 0;
}

/* 标准布局：保持/输入寄存器、线圈/离散输入 + 一个回调区间 */
static void srv_setup(modbus_server_t *srv, uint8_t addr)
{
    modbus_reg_range_t range;

    fixture_reset();
    (void)modbus_server_init(srv, NULL, addr);
    (void)modbus_server_map_regs(srv, 0U, s_hold, 8U, MODBUS_REG_HOLDING);
    (void)modbus_server_map_regs(srv, 0U, s_input, 4U, MODBUS_REG_INPUT);
    (void)modbus_server_map_bits(srv, 0U, s_coil, 8U, MODBUS_REG_COIL);
    (void)modbus_server_map_bits(srv, 0U, s_disc, 4U, MODBUS_REG_DISCRETE);

    memset(&range, 0, sizeof(range));
    range.type = MODBUS_REG_HOLDING;
    range.addr = 0x0020U;
    range.qty = 4U;
    range.read_cb = cb_read;
    range.write_cb = cb_write;
    (void)modbus_server_register_range(srv, &range);
}

/* ============================== 工具 ============================== */

/* 组 RTU 帧：slave + PDU + CRC，返回总长度 */
static uint32_t mk_frame(uint8_t slave, const uint8_t *pdu, uint32_t pdu_len,
                         uint8_t *adu)
{
    uint16_t crc;

    adu[0] = slave;
    memcpy(&adu[1], pdu, pdu_len);
    crc = modbus_crc16(adu, 1U + pdu_len);
    adu[1U + pdu_len] = (uint8_t)(crc & 0xFFU);
    adu[2U + pdu_len] = (uint8_t)(crc >> 8);
    return pdu_len + 3U;
}

/* 发一条请求，返回 poll 的返回值 */
static int do_poll(modbus_server_t *srv, uint8_t slave, const uint8_t *pdu,
                   uint32_t pdu_len, uint8_t *out, uint32_t *out_len)
{
    uint8_t adu[64];
    uint32_t n = mk_frame(slave, pdu, pdu_len, adu);

    *out_len = 0U;
    return modbus_server_poll(srv, adu, n, out, 256U, out_len);
}

/* 校验响应帧本身合法（CRC），并取回 PDU */
static int resp_pdu(const uint8_t *out, uint32_t out_len, uint8_t *slave,
                    const uint8_t **pdu, uint32_t *pdu_len)
{
    return modbus_unframe_adu(slave, out, out_len, pdu, pdu_len);
}

/* 校验异常响应：[slave][fc|0x80][code] */
static void check_exception(const uint8_t *out, uint32_t out_len, uint8_t slave,
                            uint8_t fc, uint8_t code)
{
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint8_t s;

    TF_CHECK_INT(resp_pdu(out, out_len, &s, &pdu, &pdu_len), 0);
    TF_CHECK_INT(s, slave);
    TF_CHECK_INT(pdu_len, 2U);
    TF_CHECK_INT(pdu[0], (uint8_t)(fc | 0x80U));
    TF_CHECK_INT(pdu[1], code);
}

/* ============================== 实例与地址 ============================== */

static void test_instance(void)
{
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t out[256];
    uint32_t out_len;

    tf_begin("modbus_server/实例与地址");

    TF_CHECK_INT(modbus_server_init(NULL, NULL, 1U), MODBUS_ERR_PARAM);

    fixture_reset();
    TF_CHECK_INT(modbus_server_init(&srv, NULL, 5U), 0);
    TF_CHECK_INT(modbus_server_address(&srv), 5U);
    TF_CHECK_INT(modbus_server_request_count(&srv), 0U);
    TF_CHECK_INT(modbus_server_exception_count(&srv), 0U);

    /* 地址范围：0（广播）~ 247 合法，248 忽略 */
    modbus_server_set_address(&srv, 247U);
    TF_CHECK_INT(modbus_server_address(&srv), 247U);
    modbus_server_set_address(&srv, 248U);
    TF_CHECK_INT(modbus_server_address(&srv), 247U);
    modbus_server_set_address(&srv, 0U);
    TF_CHECK_INT(modbus_server_address(&srv), 0U);

    /* 参数校验 */
    TF_CHECK_INT(modbus_server_poll(NULL, pdu, 8U, out, sizeof(out), &out_len),
                 MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_poll(&srv, NULL, 8U, out, sizeof(out), &out_len),
                 MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_poll(&srv, pdu, 8U, NULL, sizeof(out), &out_len),
                 MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_poll(&srv, pdu, 8U, out, sizeof(out), NULL),
                 MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_tick(NULL), MODBUS_ERR_PARAM);

    /* 无收发缓冲的静态实例不能 tick */
    TF_CHECK_INT(modbus_server_tick(&srv), MODBUS_ERR_PARAM);

    modbus_server_deinit(&srv);
    modbus_server_deinit(&srv);                 /* 可重复调用 */

    tf_end();
}

/* ============================== 读保持/输入寄存器 ============================== */

static void test_read_regs(void)
{
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t out[256];
    uint32_t out_len;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/读寄存器");

    srv_setup(&srv, 1U);

    /* FC03：HR0..3 = 1,2,3,4 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 4U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(s, 1U);
    TF_CHECK_INT(rp_len, 10U);                   /* fc + 字节数 + 4*2 */
    TF_CHECK_INT(rp[0], MODBUS_FC_READ_HOLDING_REGS);
    TF_CHECK_INT(rp[1], 8U);
    TF_CHECK_INT(modbus_get_be16(&rp[2]), 1U);
    TF_CHECK_INT(modbus_get_be16(&rp[4]), 2U);
    TF_CHECK_INT(modbus_get_be16(&rp[6]), 3U);
    TF_CHECK_INT(modbus_get_be16(&rp[8]), 4U);
    TF_CHECK_INT(modbus_server_request_count(&srv), 1U);

    /* FC04：IR0..1 */
    pdu[0] = MODBUS_FC_READ_INPUT_REGS;
    modbus_put_be16(&pdu[3], 2U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp[1], 4U);
    TF_CHECK_INT(modbus_get_be16(&rp[2]), 0x10U);
    TF_CHECK_INT(modbus_get_be16(&rp[4]), 0x11U);

    /* 跨区间越界（HR6..9 超出 8 个） */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 6U);
    modbus_put_be16(&pdu[3], 4U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* 未映射地址（0x100） */
    modbus_put_be16(&pdu[1], 0x0100U);
    modbus_put_be16(&pdu[3], 1U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* qty = 0 / 超上限 126 */
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 0U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);
    modbus_put_be16(&pdu[3], 126U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    TF_CHECK_INT(modbus_server_exception_count(&srv), 4U);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 读线圈/离散输入 ============================== */

static void test_read_bits(void)
{
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t out[256];
    uint32_t out_len;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/读线圈");

    srv_setup(&srv, 1U);

    /* FC01：CO0..7 = 0b00000101 -> 打包字节 0x05 */
    pdu[0] = MODBUS_FC_READ_COILS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 8U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp_len, 3U);
    TF_CHECK_INT(rp[0], MODBUS_FC_READ_COILS);
    TF_CHECK_INT(rp[1], 1U);
    TF_CHECK_INT(rp[2], 0x05U);

    /* 只读 3 位：仍按字节打包（ceil(3/8) = 1 字节） */
    modbus_put_be16(&pdu[3], 3U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp[1], 1U);
    TF_CHECK_INT(rp[2], 0x05U);

    /* FC02：DI1 = 1 -> 0x02 */
    pdu[0] = MODBUS_FC_READ_DISCRETE_INPUTS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 4U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp[0], MODBUS_FC_READ_DISCRETE_INPUTS);
    TF_CHECK_INT(rp[2], 0x02U);

    /* 越界（CO4..11 超出 8 位） */
    pdu[0] = MODBUS_FC_READ_COILS;
    modbus_put_be16(&pdu[1], 4U);
    modbus_put_be16(&pdu[3], 8U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_COILS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* qty 超 2000 */
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 2001U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_COILS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 写寄存器 ============================== */

static void test_write_regs(void)
{
    modbus_server_t srv;
    uint8_t pdu[16];
    uint8_t out[256];
    uint32_t out_len;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/写寄存器");

    srv_setup(&srv, 1U);

    /* FC06：写 HR2 = 0xBEEF，响应回显请求 PDU */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_REG;
    modbus_put_be16(&pdu[1], 2U);
    modbus_put_be16(&pdu[3], 0xBEEFU);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp_len, 5U);
    TF_CHECK_INT(modbus_get_be16(&rp[1]), 2U);
    TF_CHECK_INT(modbus_get_be16(&rp[3]), 0xBEEFU);
    TF_CHECK_INT(s_hold[2], 0xBEEFU);

    /* FC10：写 HR4..5 = 0x1111, 0x2222 */
    pdu[0] = MODBUS_FC_WRITE_MULTI_REGS;
    modbus_put_be16(&pdu[1], 4U);
    modbus_put_be16(&pdu[3], 2U);
    pdu[5] = 4U;
    modbus_put_be16(&pdu[6], 0x1111U);
    modbus_put_be16(&pdu[8], 0x2222U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 10U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp_len, 5U);
    TF_CHECK_INT(rp[0], MODBUS_FC_WRITE_MULTI_REGS);
    TF_CHECK_INT(modbus_get_be16(&rp[1]), 4U);
    TF_CHECK_INT(modbus_get_be16(&rp[3]), 2U);
    TF_CHECK_INT(s_hold[4], 0x1111U);
    TF_CHECK_INT(s_hold[5], 0x2222U);

    /* 写越界地址 -> 异常 02 */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_REG;
    modbus_put_be16(&pdu[1], 0x0100U);
    modbus_put_be16(&pdu[3], 1U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_SINGLE_REG,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* FC10 字节数与数量不符 -> 异常 03 */
    pdu[0] = MODBUS_FC_WRITE_MULTI_REGS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 2U);
    pdu[5] = 2U;                       /* 应为 4 */
    pdu[6] = 0x00U;
    pdu[7] = 0x01U;
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 8U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_MULTI_REGS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    /* FC10 qty 超 123 -> 异常 03 */
    modbus_put_be16(&pdu[3], 124U);
    pdu[5] = (uint8_t)(124U * 2U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 8U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_MULTI_REGS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 写线圈 ============================== */

static void test_write_coils(void)
{
    modbus_server_t srv;
    uint8_t pdu[16];
    uint8_t out[256];
    uint32_t out_len;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/写线圈");

    srv_setup(&srv, 1U);

    /* FC05：CO1 = ON(0xFF00)，响应回显 */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_COIL;
    modbus_put_be16(&pdu[1], 1U);
    modbus_put_be16(&pdu[3], 0xFF00U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp_len, 5U);
    TF_CHECK_INT(s_coil[1], 1U);

    /* FC05：CO0 = OFF(0x0000) */
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 0x0000U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(s_coil[0], 0U);

    /* FC05：非法线圈值 0x1234 -> 异常 03 */
    modbus_put_be16(&pdu[3], 0x1234U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_SINGLE_COIL,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    /* FC0F：CO0..2 = 0b00000110 -> CO1/CO2 置 1、CO0 清 0 */
    pdu[0] = MODBUS_FC_WRITE_MULTI_COILS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 3U);
    pdu[5] = 1U;
    pdu[6] = 0x06U;
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 7U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp[0], MODBUS_FC_WRITE_MULTI_COILS);
    TF_CHECK_INT(modbus_get_be16(&rp[1]), 0U);
    TF_CHECK_INT(modbus_get_be16(&rp[3]), 3U);
    TF_CHECK_INT(s_coil[0], 0U);
    TF_CHECK_INT(s_coil[1], 1U);
    TF_CHECK_INT(s_coil[2], 1U);

    /* FC0F：字节数与数量不符 -> 异常 03 */
    modbus_put_be16(&pdu[3], 16U);     /* 需要 2 字节 */
    pdu[5] = 1U;
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 7U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_MULTI_COILS,
                    MODBUS_EX_ILLEGAL_DATA_VALUE);

    /* 写离散输入区（只读）-> 地址未映射 -> 异常 02 */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_COIL;
    modbus_put_be16(&pdu[1], 0x0110U);
    modbus_put_be16(&pdu[3], 0xFF00U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_WRITE_SINGLE_COIL,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 错包 ============================== */

static void test_bad_frames(void)
{
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t adu[64];
    uint8_t out[256];
    uint32_t out_len;
    uint32_t n;

    tf_begin("modbus_server/错包");

    srv_setup(&srv, 1U);

    /* CRC 错：最后一个字节翻转 -> 不回复 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 1U);
    n = mk_frame(1U, pdu, 5U, adu);
    adu[n - 1U] ^= 0xFFU;
    out_len = 1234U;
    TF_CHECK_INT(modbus_server_poll(&srv, adu, n, out, sizeof(out), &out_len),
                 MODBUS_ERR_FRAME);

    /* 帧过短（3 字节，不足 slave+PDU+CRC） */
    TF_CHECK_INT(modbus_server_poll(&srv, adu, 3U, out, sizeof(out), &out_len),
                 MODBUS_ERR_FRAME);

    /* 非本机地址（本机 1，请求 2） */
    n = mk_frame(2U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_poll(&srv, adu, n, out, sizeof(out), &out_len),
                 MODBUS_ERR_RANGE);

    /* PDU 太短：FC03 只有地址没有数量 -> 不回复 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    n = mk_frame(1U, pdu, 2U, adu);
    TF_CHECK_INT(modbus_server_poll(&srv, adu, n, out, sizeof(out), &out_len),
                 MODBUS_ERR_FRAME);

    /* 非法功能码 0x2B -> 异常 01 */
    pdu[0] = 0x2BU;
    n = mk_frame(1U, pdu, 2U, adu);
    TF_CHECK_INT(modbus_server_poll(&srv, adu, n, out, sizeof(out), &out_len), 0);
    check_exception(out, out_len, 1U, 0x2BU, MODBUS_EX_ILLEGAL_FUNCTION);

    /* 输出容量不足（< slave+fc+code+crc） */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    n = mk_frame(1U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_poll(&srv, adu, n, out, 4U, &out_len),
                 MODBUS_ERR_PARAM);

    /*
     * 统计口径：
     *   - CRC 错 / 帧过短在解帧阶段失败，非本机地址在地址过滤阶段失败，
     *     三者都不计入请求数；
     *   - PDU 过短、非法功能码、输出容量不足已通过解帧与地址过滤，
     *     计入请求数（3 条）；
     *   - 只有"非法功能码"产生了异常响应（异常数 1）。
     */
    TF_CHECK_INT(modbus_server_request_count(&srv), 3U);
    TF_CHECK_INT(modbus_server_exception_count(&srv), 1U);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 广播 ============================== */

static void test_broadcast(void)
{
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t out[256];
    uint32_t out_len;

    tf_begin("modbus_server/广播");

    /* 地址 0：执行写操作但不产生响应 */
    srv_setup(&srv, 0U);

    pdu[0] = MODBUS_FC_WRITE_SINGLE_REG;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 0x0077U);
    out_len = 99U;
    TF_CHECK_INT(do_poll(&srv, 0U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(out_len, 0U);                  /* 不回复 */
    TF_CHECK_INT(s_hold[0], 0x0077U);           /* 但已写入 */
    TF_CHECK_INT(modbus_server_request_count(&srv), 1U);

    /* 广播模式同样接受任意从站地址的请求 */
    modbus_put_be16(&pdu[3], 0x0088U);
    TF_CHECK_INT(do_poll(&srv, 9U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(out_len, 0U);
    TF_CHECK_INT(s_hold[0], 0x0088U);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== tick 组帧（粘包/半包） ============================== */

typedef struct {
    uint8_t  rx[512];
    uint32_t rx_len;
    uint32_t rx_pos;
    uint8_t  tx[512];
    uint32_t tx_len;
    bool     fail_read;
} mock_io_t;

static int mock_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    mock_io_t *m = (mock_io_t *)s->user;
    uint32_t n;

    (void)timeout_ms;
    if (m == NULL || buf == NULL) {
        return -1;
    }
    if (m->fail_read) {
        return -1;
    }
    n = m->rx_len - m->rx_pos;
    if (n == 0U) {
        return 0;                              /* 本轮无数据 */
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

    if (m == NULL || buf == NULL || m->tx_len + len > sizeof(m->tx)) {
        return -1;
    }
    memcpy(&m->tx[m->tx_len], buf, len);
    m->tx_len += len;
    return (int)len;
}

static void mock_init(mock_io_t *m, stream_t *io)
{
    memset(m, 0, sizeof(*m));
    memset(io, 0, sizeof(*io));
    io->read = mock_read;
    io->write = mock_write;
    io->user = m;
}

/* 追加要"到达"的字节 */
static void mock_feed(mock_io_t *m, const uint8_t *data, uint32_t len)
{
    memcpy(&m->rx[m->rx_len], data, len);
    m->rx_len += len;
}

static void test_framing(void)
{
    static uint8_t s_rx[MODBUS_SERVER_RX_MAX];
    static uint8_t s_tx[MODBUS_RTU_MAX_ADU];
    mock_io_t m;
    stream_t io;
    modbus_server_t srv;
    uint8_t pdu[8];
    uint8_t adu[64];
    uint32_t n;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/粘包与半包");

    fixture_reset();
    mock_init(&m, &io);
    (void)modbus_server_init(&srv, &io, 1U);
    srv.rx = s_rx;                             /* 手动给收发缓冲（tick 需要） */
    srv.tx = s_tx;
    (void)modbus_server_map_regs(&srv, 0U, s_hold, 8U, MODBUS_REG_HOLDING);

    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 2U);
    n = mk_frame(1U, pdu, 5U, adu);

    /* 1) 整帧到达（gap=0：读到即认为帧尾） */
    srv.gap_ms = 0U;
    mock_feed(&m, adu, n);
    TF_CHECK_INT(modbus_server_tick(&srv), 0);
    TF_CHECK(m.tx_len > 0U);
    TF_CHECK_INT(resp_pdu(m.tx, m.tx_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(s, 1U);
    TF_CHECK_INT(rp[0], MODBUS_FC_READ_HOLDING_REGS);
    TF_CHECK_INT(modbus_get_be16(&rp[2]), 1U);
    TF_CHECK_INT(modbus_get_be16(&rp[4]), 2U);

    /* 2) 半包：先到 4 字节，静默未到时不成帧 */
    m.tx_len = 0U;
    srv.gap_ms = 100U;
    mock_feed(&m, adu, 4U);
    TF_CHECK_INT(modbus_server_tick(&srv), 0);
    TF_CHECK_INT(m.tx_len, 0U);                /* 未成帧，不回复 */
    TF_CHECK_INT(srv.rx_len, 4U);              /* 已累积 */

    /* 剩余字节到齐，但静默还没到 -> 仍不处理 */
    mock_feed(&m, &adu[4], n - 4U);
    TF_CHECK_INT(modbus_server_tick(&srv), 0);
    TF_CHECK_INT(m.tx_len, 0U);
    TF_CHECK_INT(srv.rx_len, n);

    /* 伪造"已静默超过 gap"：成帧并回复 */
    srv.rx_last_ms -= 200U;
    TF_CHECK_INT(modbus_server_tick(&srv), 0);
    TF_CHECK_INT(srv.rx_len, 0U);              /* 处理后清空 */
    TF_CHECK(m.tx_len > 0U);
    TF_CHECK_INT(resp_pdu(m.tx, m.tx_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(rp[0], MODBUS_FC_READ_HOLDING_REGS);

    /* 3) 两帧粘连：RTU 无长度域，整段 CRC 校验失败 -> 丢弃且不回复 */
    m.tx_len = 0U;
    srv.gap_ms = 0U;
    mock_feed(&m, adu, n);
    mock_feed(&m, adu, n);
    TF_CHECK_INT(modbus_server_tick(&srv), 0);
    TF_CHECK_INT(m.tx_len, 0U);                /* 坏帧：不回复 */
    TF_CHECK_INT(srv.rx_len, 0U);              /* 已丢弃 */

    /* 4) 读失败 -> MODBUS_ERR_TRANSPORT */
    m.fail_read = true;
    TF_CHECK_INT(modbus_server_tick(&srv), MODBUS_ERR_TRANSPORT);
    m.fail_read = false;

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 区间管理 ============================== */

static void test_ranges(void)
{
    modbus_server_t srv;
    modbus_reg_range_t range;
    uint8_t pdu[8];
    uint8_t out[256];
    uint32_t out_len;

    tf_begin("modbus_server/区间管理");

    srv_setup(&srv, 1U);

    /* 参数校验 */
    TF_CHECK_INT(modbus_server_register_range(&srv, NULL), MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_register_range(NULL, &range), MODBUS_ERR_PARAM);

    memset(&range, 0, sizeof(range));
    range.type = MODBUS_REG_HOLDING;
    range.addr = 0U;
    range.qty = 0U;
    TF_CHECK_INT(modbus_server_register_range(&srv, &range), MODBUS_ERR_PARAM);

    range.addr = 0xFFFFU;
    range.qty = 2U;                            /* addr + qty 溢出 */
    TF_CHECK_INT(modbus_server_register_range(&srv, &range), MODBUS_ERR_PARAM);

    TF_CHECK_INT(modbus_server_map_bits(&srv, 0U, NULL, 4U, MODBUS_REG_COIL),
                 MODBUS_ERR_PARAM);
    TF_CHECK_INT(modbus_server_set_callback(&srv, MODBUS_REG_HOLDING, 0x40U,
                                            cb_read, cb_write, NULL),
                 MODBUS_ERR_RANGE);

    /* 查找：完整覆盖才算命中 */
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_HOLDING, 0U, 8U) != NULL);
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_HOLDING, 0U, 9U) == NULL);
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_HOLDING, 7U, 2U) == NULL);
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_COIL, 0U, 8U) != NULL);
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_INPUT, 0U, 4U) != NULL);
    TF_CHECK(modbus_server_range_find(&srv, MODBUS_REG_INPUT, 0U, 0U) == NULL);

    /* 注销线圈区间后，读线圈 -> 异常 02；重复注销 -> MODBUS_ERR_RANGE */
    TF_CHECK_INT(modbus_server_unregister_range(&srv, MODBUS_REG_COIL, 0U), 0);
    TF_CHECK_INT(modbus_server_unregister_range(&srv, MODBUS_REG_COIL, 0U),
                 MODBUS_ERR_RANGE);

    pdu[0] = MODBUS_FC_READ_COILS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 4U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_COILS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 回调区间 ============================== */

static void test_callback_range(void)
{
    modbus_server_t srv;
    uint8_t pdu[16];
    uint8_t out[256];
    uint32_t out_len;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/回调区间");

    srv_setup(&srv, 1U);

    /* 读 0x20..0x21：走 read_cb */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0x0020U);
    modbus_put_be16(&pdu[3], 2U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(modbus_get_be16(&rp[2]), 0x0100U);
    TF_CHECK_INT(modbus_get_be16(&rp[4]), 0x0101U);
    TF_CHECK(s_cb_calls > 0);

    /* 写 0x22：走 write_cb */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_REG;
    modbus_put_be16(&pdu[1], 0x0022U);
    modbus_put_be16(&pdu[3], 0xABCDU);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    TF_CHECK_INT(s_shadow[2], 0xABCDU);

    /* 读跨越"数组区间"与"回调区间"（0x1F..0x22）-> 无区间完整覆盖 -> 异常 02 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0x001FU);
    modbus_put_be16(&pdu[3], 4U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* 回调返回失败 -> 异常 04（DEVICE_FAILURE） */
    s_cb_read_fail = 1;
    modbus_put_be16(&pdu[1], 0x0020U);
    modbus_put_be16(&pdu[3], 1U);
    TF_CHECK_INT(do_poll(&srv, 1U, pdu, 5U, out, &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_DEVICE_FAILURE);

    modbus_server_deinit(&srv);
    tf_end();
}

/* ============================== 无状态回调接口 ============================== */

static uint16_t s_if_regs[4];

static int if_read_regs(uint16_t addr, uint16_t qty, uint16_t *regs, void *user)
{
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > 4U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        regs[i] = s_if_regs[addr + i];
    }
    return 0;
}

static int if_write_regs(uint16_t addr, const uint16_t *regs, uint16_t qty,
                         void *user)
{
    uint16_t i;

    (void)user;
    if ((uint32_t)addr + qty > 4U) {
        return -1;
    }
    for (i = 0U; i < qty; i++) {
        s_if_regs[addr + i] = regs[i];
    }
    return 0;
}

static void test_iface(void)
{
    modbus_server_if_t iface;
    uint8_t pdu[16];
    uint8_t adu[64];
    uint8_t out[256];
    uint32_t out_len;
    uint32_t n;
    const uint8_t *rp;
    uint32_t rp_len;
    uint8_t s;

    tf_begin("modbus_server/回调接口");

    memset(&iface, 0, sizeof(iface));
    iface.read_holding = if_read_regs;
    iface.write_regs = if_write_regs;
    s_if_regs[0] = 0x1234U;
    s_if_regs[1] = 0x5678U;

    /* 读 2 个保持寄存器 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 0U);
    modbus_put_be16(&pdu[3], 2U);
    n = mk_frame(1U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_process(1U, &iface, adu, n, out, sizeof(out),
                                       &out_len), 0);
    TF_CHECK_INT(resp_pdu(out, out_len, &s, &rp, &rp_len), 0);
    TF_CHECK_INT(modbus_get_be16(&rp[2]), 0x1234U);
    TF_CHECK_INT(modbus_get_be16(&rp[4]), 0x5678U);

    /* 写一个寄存器 */
    pdu[0] = MODBUS_FC_WRITE_SINGLE_REG;
    modbus_put_be16(&pdu[1], 3U);
    modbus_put_be16(&pdu[3], 0x9ABCu);
    n = mk_frame(1U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_process(1U, &iface, adu, n, out, sizeof(out),
                                       &out_len), 0);
    TF_CHECK_INT(s_if_regs[3], 0x9ABCu);

    /* 越界读：回调返回失败 -> 异常 02 */
    pdu[0] = MODBUS_FC_READ_HOLDING_REGS;
    modbus_put_be16(&pdu[1], 3U);
    modbus_put_be16(&pdu[3], 4U);
    n = mk_frame(1U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_process(1U, &iface, adu, n, out, sizeof(out),
                                       &out_len), 0);
    check_exception(out, out_len, 1U, MODBUS_FC_READ_HOLDING_REGS,
                    MODBUS_EX_ILLEGAL_DATA_ADDR);

    /* 非本机地址 / 非法帧 */
    n = mk_frame(2U, pdu, 5U, adu);
    TF_CHECK_INT(modbus_server_process(1U, &iface, adu, n, out, sizeof(out),
                                       &out_len), MODBUS_ERR_RANGE);
    /* 无状态接口直接透传解帧错误码（CRC 校验失败返回 -1） */
    n = mk_frame(1U, pdu, 5U, adu);
    adu[n - 1U] ^= 0x5AU;
    TF_CHECK_INT(modbus_server_process(1U, &iface, adu, n, out, sizeof(out),
                                       &out_len), -1);

    tf_end();
}

/* ============================== 入口 ============================== */

void ut_modbus_server(void)
{
    test_instance();
    test_read_regs();
    test_read_bits();
    test_write_regs();
    test_write_coils();
    test_bad_frames();
    test_broadcast();
    test_framing();
    test_ranges();
    test_callback_range();
    test_iface();
}
