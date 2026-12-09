/*
 * modbus_server_registers.c - 从站寄存器/线圈映射表
 *
 * 只负责区间表的增删查与数据访问；请求解析/组帧在 modbus_server.c。
 */

#include "modbus_server_registers.h"

#include "modbus.h"

#include <string.h>

/* ============================== 映射表生命周期 ============================== */

/*
 * 初始化映射表：整体清零实例，设置地址与默认帧间静默，再初始化 vec。
 * 注意这里会清掉 io/rx/tx 等字段，必须在绑定流之前调用
 * （modbus_server_init 正是先调用本函数再设置 io）。
 * vec_init 使用预分配容量（MODBUS_SERVER_MAX_RANGES），无动态扩容。
 */
void modbus_server_register_init(modbus_server_t *srv, uint8_t address)
{
    if (srv == NULL) {
        return;
    }
    memset(srv, 0, sizeof(*srv));
    srv->address = address;
    srv->gap_ms = MODBUS_RTU_GAP_MS;
    (void)vec_init(&srv->ranges, sizeof(modbus_reg_range_t),
                   MODBUS_SERVER_MAX_RANGES);
}

/* 释放区间表内存；不释放 srv 本身，可重复调用 */
void modbus_server_register_deinit(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    vec_deinit(&srv->ranges);
}

/* ============================== 区间注册 ============================== */

/*
 * 注册一个连续区间（结构体整体拷贝，区间内的 data/bits 指针仍指向调用方内存）。
 * 参数校验：
 *   - qty 不能为 0；
 *   - addr + qty 不能越过 16 位地址空间（0x10000）。
 * 返回 0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_NO_MEMORY 表已满。
 */
int modbus_server_register_range(modbus_server_t *srv, const modbus_reg_range_t *range)
{
    if (srv == NULL || range == NULL || range->qty == 0U ||
        (uint32_t)range->addr + range->qty > 0x10000U) {
        return MODBUS_ERR_PARAM;
    }
    if (vec_push(&srv->ranges, range) != 0) {
        return MODBUS_ERR_NO_MEMORY;
    }
    return 0;
}

/*
 * 注册直接映射的寄存器数组（保持调用方指针，不拷贝数据）。
 * data 长度必须 >= qty，生命周期由调用方保证；
 * 返回 0 / MODBUS_ERR_PARAM / MODBUS_ERR_NO_MEMORY。
 */
int modbus_server_map_regs(modbus_server_t *srv, uint16_t addr,
                           uint16_t *data, uint16_t qty, modbus_reg_type_e type)
{
    modbus_reg_range_t range;

    if (data == NULL) {
        return MODBUS_ERR_PARAM;
    }
    memset(&range, 0, sizeof(range));
    range.type = type;
    range.addr = addr;
    range.qty = qty;
    range.data = data;
    return modbus_server_register_range(srv, &range);
}

/*
 * 注册直接映射的位数组：每个元素为 0/1（每字节一个逻辑位，非位打包）。
 * bits 长度必须 >= qty；返回 0 / MODBUS_ERR_PARAM / MODBUS_ERR_NO_MEMORY。
 * 若需要真正的位打包存储，请改用寄存器区间 + bits 字段由上层自行处理。
 */
int modbus_server_map_bits(modbus_server_t *srv, uint16_t addr,
                           uint8_t *bits, uint16_t qty, modbus_reg_type_e type)
{
    modbus_reg_range_t range;

    if (bits == NULL) {
        return MODBUS_ERR_PARAM;
    }
    memset(&range, 0, sizeof(range));
    range.type = type;
    range.addr = addr;
    range.qty = qty;
    range.bits = bits;
    return modbus_server_register_range(srv, &range);
}

/*
 * 为已注册区间绑定读/写回调（按 type + 起始 addr 精确匹配）。
 * 回调优先于 data/bits；两个回调都传 NULL 等价于清除回调。
 * 返回 0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_RANGE 未找到区间。
 */
int modbus_server_set_callback(modbus_server_t *srv, modbus_reg_type_e type, uint16_t addr,
                               modbus_server_read_cb read_cb,
                               modbus_server_write_cb write_cb, void *user)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type == type && r->addr == addr) {
            r->read_cb = read_cb;
            r->write_cb = write_cb;
            r->user = user;
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/*
 * 注销指定 type + 起始 addr 的区间（移除后后续元素前移）。
 * 返回 0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_RANGE 未找到区间。
 */
int modbus_server_unregister_range(modbus_server_t *srv, modbus_reg_type_e type,
                                   uint16_t addr)
{
    uint32_t i;

    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type == type && r->addr == addr) {
            (void)vec_remove(&srv->ranges, i, NULL);
            return 0;
        }
    }
    return MODBUS_ERR_RANGE;
}

/* ============================== 内部接口 ============================== */

/*
 * 查找能完整覆盖 [addr, addr+qty) 的区间。
 * 要求同类型、起始地址不高于 addr、且结束地址覆盖请求范围；
 * 多个区间重叠时返回最先匹配的一个（注册顺序优先）。
 * 返回 NULL 表示未命中（调用方据此回异常码 02）。
 */
modbus_reg_range_t *modbus_server_range_find(modbus_server_t *srv,
                                             modbus_reg_type_e type,
                                             uint16_t addr, uint16_t qty)
{
    uint32_t i;

    if (srv == NULL || qty == 0U) {
        return NULL;
    }
    for (i = 0U; i < vec_size(&srv->ranges); i++) {
        modbus_reg_range_t *r = (modbus_reg_range_t *)vec_at(&srv->ranges, i);

        if (r->type != type || addr < r->addr) {
            continue;
        }
        if ((uint32_t)addr + qty > (uint32_t)r->addr + r->qty) {
            continue;
        }
        return r;
    }
    return NULL;
}

/*
 * 从区间读取 qty 个逻辑值：优先级 read_cb > data > bits。
 * 线圈/离散输入统一归一化为 0/1，便于上层按位打包。
 * 返回回调结果（0 成功，非 0 表示访问失败）；区间未配置数据源返回 -1。
 * 不做范围检查：调用方需先用 range_find 保证请求落在区间内。
 */
int modbus_server_range_read(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                             uint16_t *values)
{
    uint16_t i;

    if (range == NULL || values == NULL) {
        return -1;
    }
    if (range->read_cb != NULL) {
        return range->read_cb(addr, values, qty, range->user);
    }
    if (range->data != NULL) {
        for (i = 0U; i < qty; i++) {
            values[i] = range->data[(uint32_t)(addr - range->addr) + i];
        }
        return 0;
    }
    if (range->bits != NULL) {
        for (i = 0U; i < qty; i++) {
            values[i] = range->bits[(uint32_t)(addr - range->addr) + i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}

/*
 * 向区间写入 qty 个逻辑值：优先级 write_cb > data > bits。
 * 写入 bits 时把非 0 统一写为 1；data 数组按原值写入。
 * 返回回调结果（0 成功，非 0 表示访问失败）；区间未配置数据源返回 -1。
 * 不做范围检查：调用方需先用 range_find 保证请求落在区间内。
 */
int modbus_server_range_write(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                              const uint16_t *values)
{
    uint16_t i;

    if (range == NULL || values == NULL) {
        return -1;
    }
    if (range->write_cb != NULL) {
        return range->write_cb(addr, values, qty, range->user);
    }
    if (range->data != NULL) {
        for (i = 0U; i < qty; i++) {
            range->data[(uint32_t)(addr - range->addr) + i] = values[i];
        }
        return 0;
    }
    if (range->bits != NULL) {
        for (i = 0U; i < qty; i++) {
            range->bits[(uint32_t)(addr - range->addr) + i] = values[i] ? 1U : 0U;
        }
        return 0;
    }
    return -1;
}
