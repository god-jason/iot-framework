/*
 * modbus_protocol.c - Modbus 的 protocol_t 适配与注册
 */

#include "modbus_protocol.h"

#include "modbus.h"
#include "ros_mem.h"
#include "thing.h"
#include "modbus_decode.h"
#include "var.h"
#include "vec.h"

/* ============================== 小工具 ============================== */

/* var 数值视图：非数值类型按默认值处理 */
static float var_num(const var_t *v, float def)
{
    if (v == NULL) {
        return def;
    }
    if (v->type == VAR_INT32) {
        return (float)v->value.i32;
    }
    if (v->type == VAR_FLOAT32) {
        return v->value.f32;
    }
    return def;
}

/* 配置项数值：config 为空或字段缺失时取默认值 */
static float cfg_num(const var_t *config, const char *key, float def)
{
    if (config == NULL) {
        return def;
    }
    return var_num(var_object_get(config, key), def);
}

/* 是否是寄存器类属性（线圈/离散输入需要位图，不走寄存器镜像） */
static bool prop_is_reg(uint8_t reg)
{
    return (reg == THING_REG_HOLDING || reg == THING_REG_INPUT);
}

/* ============================== 协议回调 ============================== */

/* 创建实例：分配主站上下文，按 config 设置从站地址/超时/帧间隔 */
static void *mb_create(stream_t *io, var_t *config)
{
    modbus_master_t *c;
    uint8_t addr;
    uint32_t timeout_ms;
    uint32_t gap_ms;

    c = (modbus_master_t *)ros_mem_calloc(1U, sizeof(*c));
    if (c == NULL) {
        return NULL;
    }
    addr = (uint8_t)cfg_num(config, "address", (float)MODBUS_PROTO_DEFAULT_ADDRESS);
    timeout_ms = (uint32_t)cfg_num(config, "timeout_ms",
                                   (float)MODBUS_PROTO_DEFAULT_TIMEOUT);
    gap_ms = (uint32_t)cfg_num(config, "gap_ms", (float)MODBUS_RTU_GAP_MS);

    if (modbus_master_init(c, addr, io, timeout_ms) != 0) {
        ros_mem_free(c);
        return NULL;
    }
    modbus_master_set_gap(c, gap_ms);
    return c;
}

/* 读：按 reg 选功能码；out_len 返回字节数 */
static int mb_read(void *ctx, uint16_t address, uint16_t reg, uint16_t len,
                   void *out, uint16_t *out_len)
{
    modbus_master_t *c = (modbus_master_t *)ctx;
    uint16_t bytes = 0U;
    int rc;

    if (c == NULL || out == NULL || len == 0U) {
        return PROTOCOL_ERR_PARAM;
    }
    switch (reg) {
    case THING_REG_COIL:
        rc = modbus_master_read_coils(c, address, len, (uint8_t *)out);
        bytes = (uint16_t)modbus_bits_to_bytes(len);
        break;
    case THING_REG_DISCRETE:
        rc = modbus_master_read_discrete(c, address, len, (uint8_t *)out);
        bytes = (uint16_t)modbus_bits_to_bytes(len);
        break;
    case THING_REG_INPUT:
        rc = modbus_master_read_input(c, address, len, (uint16_t *)out);
        bytes = (uint16_t)(len * 2U);
        break;
    case THING_REG_HOLDING:
        rc = modbus_master_read_holding(c, address, len, (uint16_t *)out);
        bytes = (uint16_t)(len * 2U);
        break;
    default:
        return PROTOCOL_ERR_PARAM;
    }
    if (rc != 0) {
        return (rc < 0) ? PROTOCOL_ERR_IO : rc;   /* >0：Modbus 异常码透传 */
    }
    if (out_len != NULL) {
        *out_len = bytes;
    }
    return PROTOCOL_OK;
}

/* 写：仅保持寄存器（FC06 单写 / FC10 多写），len 为字节数 */
static int mb_write(void *ctx, uint16_t address, uint16_t reg, void *data,
                    uint16_t *len)
{
    modbus_master_t *c = (modbus_master_t *)ctx;
    const uint16_t *regs = (const uint16_t *)data;
    uint16_t bytes;
    uint16_t qty;
    int rc;

    if (c == NULL || data == NULL || len == NULL || *len < 2U) {
        return PROTOCOL_ERR_PARAM;
    }
    if (reg != THING_REG_HOLDING) {
        return PROTOCOL_ERR_NOTSUP;               /* 线圈/输入区不支持写 */
    }
    bytes = (uint16_t)(*len & ~1U);               /* 只写整寄存器 */
    qty = (uint16_t)(bytes / 2U);
    if (qty == 1U) {
        rc = modbus_master_write_reg(c, address, regs[0]);
    } else {
        rc = modbus_master_write_regs(c, address, qty, regs);
    }
    if (rc != 0) {
        return (rc < 0) ? PROTOCOL_ERR_IO : rc;
    }
    *len = bytes;
    return PROTOCOL_OK;
}

/* 解码：寄存器镜像（u16 数组，地址从 0 起）-> var 对象 */
static int mb_decode(void *ctx, thing_model_t *model, void *data, uint16_t len,
                     var_t *obj)
{
    const uint16_t *regs = (const uint16_t *)data;
    uint16_t nregs;
    uint32_t i;

    (void)ctx;
    if (model == NULL || data == NULL || obj == NULL || (len & 1U) != 0U) {
        return PROTOCOL_ERR_PARAM;
    }
    nregs = (uint16_t)(len / 2U);
    for (i = 0U; i < vec_size(&model->properties); i++) {
        const thing_property_t *p = (const thing_property_t *)vec_at(&model->properties, i);
        float v;

        if (p == NULL || !prop_is_reg(p->register_type)) {
            continue;                             /* 线圈/离散输入需要位图 */
        }
        if (modbus_property_decode(p, 0U, regs, nregs, NULL, 0U, &v) != 0) {
            continue;                             /* 越界或格式不支持：跳过 */
        }
        (void)var_object_put_float32(obj, p->key, v);
    }
    return PROTOCOL_OK;
}

/* 编码：var 对象 -> 寄存器镜像；*len 入参为容量字节数，返回实际字节数 */
static int mb_encode(void *ctx, thing_model_t *model, var_t *obj, void *data,
                     uint16_t *len)
{
    uint16_t *regs = (uint16_t *)data;
    uint16_t cap;
    uint16_t used = 0U;
    uint32_t i;

    (void)ctx;
    if (model == NULL || data == NULL || obj == NULL || len == NULL) {
        return PROTOCOL_ERR_PARAM;
    }
    cap = (uint16_t)((*len) / 2U);
    for (i = 0U; i < vec_size(&model->properties); i++) {
        const thing_property_t *p = (const thing_property_t *)vec_at(&model->properties, i);
        const var_t *v;
        float f;
        uint16_t span;

        if (p == NULL || !prop_is_reg(p->register_type)) {
            continue;
        }
        v = var_object_get(obj, p->key);
        if (v == NULL) {
            continue;                             /* 对象里没有该属性 */
        }
        f = var_num(v, 0.0f);
        if (modbus_property_encode(p, 0U, f, regs, cap, NULL, 0U) != 0) {
            return PROTOCOL_ERR_PARAM;            /* 越界/值非法 */
        }
        span = (uint16_t)(p->address + modbus_fmt_regs((uint8_t)p->format));
        if (span > used) {
            used = span;
        }
    }
    *len = (uint16_t)(used * 2U);
    return PROTOCOL_OK;
}

/* 销毁实例：只释放上下文，字节流归调用方 */
static int mb_destroy(void *ctx)
{
    if (ctx != NULL) {
        ros_mem_free(ctx);
    }
    return PROTOCOL_OK;
}

/* ============================== 注册 ============================== */

static const protocol_t MODBUS_PROTOCOL = {
    .name = "modbus",
    .version = "1.0",
    .create = mb_create,
    .read = mb_read,
    .write = mb_write,
    .decode = mb_decode,
    .encode = mb_encode,
    .destroy = mb_destroy
};

const protocol_t *modbus_protocol(void)
{
    return &MODBUS_PROTOCOL;
}

int modbus_protocol_register(void)
{
    return protocol_register(&MODBUS_PROTOCOL);
}
