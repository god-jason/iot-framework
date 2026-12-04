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

#ifndef MODBUS_POLLER_MAX_REGS
#define MODBUS_POLLER_MAX_REGS 64U
#endif
#ifndef MODBUS_POLLER_GAP
#define MODBUS_POLLER_GAP 8U
#endif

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

/* ============================== 读取块规整 ============================== */

/* 属性占用的地址宽度：线圈/离散输入按 1 位，寄存器按 format 推导 */
static uint16_t prop_span(const thing_property_t *p)
{
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        return 1U;
    }
    return modbus_fmt_regs((uint8_t)p->format);
}

/* 排序辅助：按 (寄存器类型首次出现顺序, address) 升序 */
typedef struct {
    uint16_t idx;
    uint8_t  reg;
    uint8_t  rank;
    uint16_t addr;
    uint16_t span;
} poller_order_t;

/*
 * 生成读取块并写回 model->pollers：
 *   1) 属性按（寄存器类型首次出现次序, address）升序；
 *   2) 同一寄存器类型内贪心合并：空隙 <= MODBUS_POLLER_GAP 且合并后
 *      不超过 MODBUS_POLLER_MAX_REGS 就并入；
 *   3) 回填每个属性的 poller 下标。
 */
static int build_pollers(thing_model_t *model)
{
    uint32_t n = vec_size(&model->properties);
    uint32_t i;
    uint32_t j;
    poller_order_t *ord;
    int cur = -1;
    vec_t *pollers = &model->pollers;

    if (pollers->elem_size == 0U &&
        vec_init(pollers, (uint32_t)sizeof(thing_poller_t), 4U) != 0) {
        return PROTOCOL_ERR_NOMEM;
    }
    vec_clear(pollers);
    if (n == 0U) {
        return PROTOCOL_OK;
    }
    ord = (poller_order_t *)ros_mem_malloc(n * sizeof(*ord));
    if (ord == NULL) {
        return PROTOCOL_ERR_NOMEM;
    }
    for (i = 0U; i < n; i++) {
        thing_property_t *p =
            (thing_property_t *)vec_at(&model->properties, i);
        uint8_t regs[8];
        uint8_t nreg = 0U;
        uint32_t k;

        p->poller = 0xFFFFU;
        ord[i].idx = (uint16_t)i;
        ord[i].reg = (uint8_t)p->register_type;
        ord[i].addr = p->address;
        ord[i].span = prop_span(p);

        for (k = 0U; k < nreg; k++) {
            if (regs[k] == p->register_type) {
                break;
            }
        }
        if (k == nreg && nreg < (uint8_t)(sizeof(regs) / sizeof(regs[0]))) {
            regs[nreg++] = (uint8_t)p->register_type;
        }
        ord[i].rank = (uint8_t)k;
    }

    /* 插入排序（属性数很少） */
    for (i = 1U; i < n; i++) {
        poller_order_t key = ord[i];

        j = i;
        while (j > 0U && (ord[j - 1U].rank > key.rank ||
                          (ord[j - 1U].rank == key.rank &&
                           ord[j - 1U].addr > key.addr))) {
            ord[j] = ord[j - 1U];
            j--;
        }
        ord[j] = key;
    }

    for (i = 0U; i < n; i++) {
        thing_property_t *p =
            (thing_property_t *)vec_at(&model->properties, ord[i].idx);
        thing_poller_t *pl;

        if (cur >= 0) {
            pl = (thing_poller_t *)vec_at(pollers, (uint32_t)cur);
            if (pl != NULL && pl->reg == ord[i].reg) {
                uint32_t end = (uint32_t)pl->addr + pl->len;
                uint32_t stop = (uint32_t)ord[i].addr + ord[i].span;

                if (ord[i].addr >= pl->addr && stop <= end) {
                    p->poller = (uint16_t)cur;
                    continue;
                }
                if (ord[i].addr >= pl->addr &&
                    (uint32_t)ord[i].addr <= end + MODBUS_POLLER_GAP &&
                    stop - pl->addr <= MODBUS_POLLER_MAX_REGS) {
                    pl->len = (uint16_t)(stop - pl->addr);
                    p->poller = (uint16_t)cur;
                    continue;
                }
            }
        }

        {
            thing_poller_t np;

            np.reg = ord[i].reg;
            np.addr = ord[i].addr;
            np.len = ord[i].span;
            if (np.len == 0U || np.len > MODBUS_POLLER_MAX_REGS) {
                ros_mem_free(ord);
                return PROTOCOL_ERR_PARAM;
            }
            if (vec_push(pollers, &np) != 0) {
                ros_mem_free(ord);
                return PROTOCOL_ERR_NOMEM;
            }
            cur = (int)(vec_size(pollers) - 1U);
            p->poller = (uint16_t)cur;
        }
    }

    ros_mem_free(ord);
    return PROTOCOL_OK;
}

static int mb_normalize(thing_model_t *model)
{
    if (model == NULL || model->id[0] == '\0') {
        return PROTOCOL_ERR_PARAM;
    }
    return build_pollers(model);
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
    .destroy = mb_destroy,
    .normalize = mb_normalize
};

const protocol_t *modbus_protocol(void)
{
    return &MODBUS_PROTOCOL;
}

int modbus_protocol_register(void)
{
    return protocol_register(&MODBUS_PROTOCOL);
}
