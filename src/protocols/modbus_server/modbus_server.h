#ifndef MODBUS_SERVER_H
#define MODBUS_SERVER_H

/*
 * modbus_server.h - Modbus 服务端（从站）单个实例
 *
 * 一个 modbus_server_t 代表一路从站实例，对外提供：
 *   - 生命周期：静态内存 init/deinit，动态内存 create/destroy；
 *   - 地址与统计：set/address、request/exception 计数；
 *   - 请求处理：poll（一条 RTU ADU，需先注册区间，
 *                见 modbus_server_registers.h）；
 *   - 字节流驱动：tick（收字节 -> 帧间静默判帧 -> 处理 -> 回复）；
 *   - 无状态回调接口：process（应用直接提供读写回调，一次性处理）。
 *
 * 默认单例（读配置 + 打开 UART + 接收任务）见 modbus_server_default.h。
 *
 * 请求处理顺序：解帧 -> 地址过滤 -> 功能码分发 -> 数据访问 -> 组响应。
 * 广播地址 0：执行写操作但不产生响应。
 */

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "modbus.h"
#include "modbus_server_registers.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 回调接口（无实例状态） ============================== */

/* 数据访问接口：由应用实现，直接提供线圈/寄存器数据 */
typedef int (*modbus_read_bits_fn)(uint16_t addr, uint16_t qty, uint8_t *bits, void *user);
typedef int (*modbus_read_regs_fn)(uint16_t addr, uint16_t qty, uint16_t *regs, void *user);
typedef int (*modbus_write_bits_fn)(uint16_t addr, const uint8_t *bits, uint16_t qty,
                                    void *user);
typedef int (*modbus_write_regs_fn)(uint16_t addr, const uint16_t *regs, uint16_t qty,
                                    void *user);

typedef struct {
    modbus_read_bits_fn  read_coils;      /* FC01：读线圈，bits 为打包位数据 */
    modbus_read_bits_fn  read_discrete;   /* FC02：读离散输入 */
    modbus_read_regs_fn  read_holding;    /* FC03：读保持寄存器 */
    modbus_read_regs_fn  read_input;      /* FC04：读输入寄存器 */
    modbus_write_bits_fn write_coils;     /* FC05 / FC0F：写线圈 */
    modbus_write_regs_fn write_regs;      /* FC06 / FC10：写寄存器 */
    void *user;                           /* 透传给上述回调的上下文 */
} modbus_server_if_t;

/*
 * 处理一条请求 ADU 并生成响应 ADU（含异常响应）。
 * 返回 0 成功（out_len 为响应长度）；负值表示输入帧非法或非本机地址
 * （此时不应回复）。
 */
int modbus_server_process(uint8_t slave, const modbus_server_if_t *iface,
                          const uint8_t *adu, uint32_t len,
                          uint8_t *out, uint32_t capacity, uint32_t *out_len);

/* ============================== 实例 ============================== */

/*
 * 从站实例。
 *   address : 本机地址；0 表示广播模式（只处理不回复）
 *   io      : 绑定的字节流（静态实例可为 NULL，只用 poll 处理 ADU）
 *   ranges  : 已注册区间表（元素为 modbus_reg_range_t）
 *   rx/tx   : tick 组帧缓冲（仅 create 分配的实例带缓冲）
 */
struct modbus_server {
    uint8_t     address;
    stream_t   *io;
    vec_t       ranges;
    uint32_t    request_count;
    uint32_t    exception_count;
    uint32_t    gap_ms;              /* 帧间静默时间（3.5 字符时间） */
    uint8_t    *rx;
    uint32_t    rx_len;
    uint32_t    rx_last_ms;
    uint8_t    *tx;
};

/*
 * 在调用方内存上初始化实例（io 可为 NULL）。
 * 只初始化映射表、地址与统计；不带收发缓冲，因此只能使用 poll()。
 * 返回 0 成功；MODBUS_ERR_PARAM 表示 srv 为空。
 */
int  modbus_server_init(modbus_server_t *srv, stream_t *io, uint8_t address);

/* 释放实例资源（映射表）；不释放 srv 本身，可重复调用 */
void modbus_server_deinit(modbus_server_t *srv);

/*
 * 创建绑定到指定字节流的实例（地址默认 1），内部自带收发缓冲，
 * 可用 modbus_server_tick() 驱动。实例由 ros_mem 分配。
 * 返回实例指针；io 为空或内存不足返回 NULL。
 */
modbus_server_t *modbus_server_create(stream_t *io);

/* 销毁 create() 创建的实例（释放映射表与实例内存，不关闭 io） */
void modbus_server_destroy(modbus_server_t *srv);

/* 设置/读取本机地址（0=广播，1..247 有效） */
void    modbus_server_set_address(modbus_server_t *srv, uint8_t address);
uint8_t modbus_server_address(const modbus_server_t *srv);

/*
 * 处理一条请求 ADU（映射表路径）：返回 0 成功（广播时 out_len=0）；
 * 负值表示帧非法 / 非本机地址（不应回复）。
 */
int modbus_server_poll(modbus_server_t *srv, const uint8_t *in, uint32_t in_len,
                       uint8_t *out, uint32_t out_capacity, uint32_t *out_len);

/*
 * 驱动绑定流（非阻塞）：取走已就绪字节 -> 按帧间静默拼包 ->
 * 解帧/处理 -> 需要时写回响应。
 * 返回：0 无完整帧或已处理；MODBUS_ERR_TRANSPORT 读/写失败；
 *       MODBUS_ERR_PARAM 实例未绑定流或没有收发缓冲。
 */
int modbus_server_tick(modbus_server_t *srv);

/* 运行统计 */
uint32_t modbus_server_request_count(const modbus_server_t *srv);
uint32_t modbus_server_exception_count(const modbus_server_t *srv);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_SERVER_H */
