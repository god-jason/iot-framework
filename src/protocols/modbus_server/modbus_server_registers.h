#ifndef MODBUS_SERVER_REGISTERS_H
#define MODBUS_SERVER_REGISTERS_H

/*
 * modbus_server_registers.h - 从站寄存器/线圈映射表
 *
 * 按类型/地址注册连续区间：区间可直接映射到数组，也可绑定读/写回调
 * （回调优先）。实例结构定义与请求处理见 modbus_server.h。
 */

#include <stdint.h>
#include <stdbool.h>

#include "vec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 实例类型（完整定义在 modbus_server.h） */
typedef struct modbus_server modbus_server_t;

/* 寄存器区类型：决定哪些功能码可访问、以及是否允许写 */
typedef enum {
    MODBUS_REG_COIL = 0,        /* FC01 / FC05 / FC0F，值 0/1 */
    MODBUS_REG_DISCRETE,        /* FC02，只读 */
    MODBUS_REG_HOLDING,         /* FC03 / FC06 / FC10 */
    MODBUS_REG_INPUT            /* FC04，只读 */
} modbus_reg_type_e;

/*
 * 读写回调：values 为 qty 个逻辑值（线圈/离散输入为 0/1）。
 * 返回 0 成功，非 0 表示访问失败（从站返回异常码 04）。
 */
typedef int (*modbus_server_read_cb)(uint16_t addr, uint16_t *values, uint16_t qty,
                                     void *user);
typedef int (*modbus_server_write_cb)(uint16_t addr, const uint16_t *values, uint16_t qty,
                                      void *user);

/* 寄存器区间描述：以下三种存储/回调方式任选，优先级 read_cb/write_cb > data > bits */
typedef struct {
    modbus_reg_type_e type;     /* 区间类型（线圈/离散/保持/输入） */
    uint16_t addr;              /* 起始地址 */
    uint16_t qty;               /* 数量（地址范围 [addr, addr+qty)） */

    uint16_t *data;             /* 直接映射的寄存器/值数组（长度 qty） */
    uint8_t  *bits;             /* 线圈/离散输入的位数组（长度 qty，每字节 0/1） */

    modbus_server_read_cb  read_cb;  /* 读回调，非空时优先于 data/bits */
    modbus_server_write_cb write_cb; /* 写回调，非空时优先于 data/bits */
    void *user;                      /* 回调上下文 */
} modbus_reg_range_t;

/* 映射表初始容量，可在编译时用 -D 覆盖 */
#ifndef MODBUS_SERVER_MAX_RANGES
#define MODBUS_SERVER_MAX_RANGES    16
#endif

/* 单帧接收缓冲（RTU ADU 上限 256） */
#ifndef MODBUS_SERVER_RX_MAX
#define MODBUS_SERVER_RX_MAX        256U
#endif

/* ============================== 映射表生命周期 ============================== */

/*
 * 初始化映射表：清零实例、设置从站地址与默认帧间静默。
 * 仅处理映射表与统计，不绑定流（流由 modbus_server_init/create 设置）。
 * 用完后调用 modbus_server_register_deinit()。
 */
void modbus_server_register_init(modbus_server_t *srv, uint8_t address);

/* 释放映射表内存（不释放 srv 本身）；可重复调用 */
void modbus_server_register_deinit(modbus_server_t *srv);

/* ============================== 区间注册 ============================== */

/*
 * 注册连续寄存器/线圈区间（结构体整体拷贝）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法或地址越界；
 *       MODBUS_ERR_NO_MEMORY 内存不足。
 */
int modbus_server_register_range(modbus_server_t *srv, const modbus_reg_range_t *range);

/* 注册直接映射数组（regs 类型用 uint16 数组；coil/discrete 用 uint8 位数组） */
int modbus_server_map_regs(modbus_server_t *srv, uint16_t addr,
                           uint16_t *data, uint16_t qty, modbus_reg_type_e type);
int modbus_server_map_bits(modbus_server_t *srv, uint16_t addr,
                           uint8_t *bits, uint16_t qty, modbus_reg_type_e type);

/* 为已注册区间绑定读/写回调（回调优先于直接映射）
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_RANGE 未找到匹配区间。 */
int modbus_server_set_callback(modbus_server_t *srv, modbus_reg_type_e type, uint16_t addr,
                               modbus_server_read_cb read_cb,
                               modbus_server_write_cb write_cb, void *user);

/* 注销指定类型/起始地址的区间，返回 0 或 MODBUS_ERR_RANGE */
int modbus_server_unregister_range(modbus_server_t *srv, modbus_reg_type_e type,
                                   uint16_t addr);

/* ============================== 内部接口（请求处理使用） ============================== */

/* 查找能完整覆盖 [addr, addr+qty) 的区间；未命中返回 NULL */
modbus_reg_range_t *modbus_server_range_find(modbus_server_t *srv,
                                             modbus_reg_type_e type,
                                             uint16_t addr, uint16_t qty);

/* 从区间读/写 qty 个逻辑值；返回 0 成功，-1 表示区间未配置数据源 */
int modbus_server_range_read(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                             uint16_t *values);
int modbus_server_range_write(modbus_reg_range_t *range, uint16_t addr, uint16_t qty,
                              const uint16_t *values);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_SERVER_REGISTERS_H */
