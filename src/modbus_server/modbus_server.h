#ifndef MODBUS_SERVER_H
#define MODBUS_SERVER_H

/*
 * modbus_server.h - Modbus 服务端（从站）
 *
 * 三种用法：
 *   1) 回调接口：modbus_server_process()，无状态，适合简单映射；
 *   2) 手动实例：modbus_server_create(stream_t *io) 绑定任意字节流
 *      （虚拟/网络通道），由调用方周期调用 modbus_server_tick() 收数据、
 *      拼包/拆包并回复；寄存器通过 modbus_server_register_range() 等注册；
 *   3) 单例服务：modbus_server_init() 读取配置并打开 UART、创建单例实例，
 *      modbus_server_start() 启动接收任务，见 modbus_server_svc.h。
 *
 * 请求处理顺序：解帧 -> 地址过滤 -> 功能码分发 -> 数据访问 -> 组响应。
 * 广播地址 0：执行写操作但不产生响应。
 */

#include "modbus.h"
#include "modbus_server_regs.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================= 回调接口（一次性处理） ================= */

/* 从站数据访问接口：由应用实现，绑定具体线圈/寄存器映射。 */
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

/* 处理一条请求 ADU 并生成响应 ADU（含异常响应）。
 * 返回 0 成功（out_len 为响应长度）；返回负值表示输入帧非法（不应回复）。 */
int modbus_server_process(uint8_t slave, const modbus_server_if_t *iface,
                          const uint8_t *adu, uint32_t len,
                          uint8_t *out, uint32_t capacity, uint32_t *out_len);

/* ================= 手动实例（绑定字节流） ================= */

/*
 * 创建绑定到指定字节流的从站实例（地址默认 1）。
 * io 在实例生命周期内必须保持有效；实例由 ros_mem 分配。
 * 返回实例指针；参数为空或内存不足返回 NULL。
 */
modbus_server_t *modbus_server_create(stream_t *io);

/* 销毁手动实例：释放映射表与实例内存（不关闭 io）。 */
void modbus_server_destroy(modbus_server_t *srv);

/*
 * 处理流上的数据（非阻塞）：取走已就绪字节 -> 按帧间静默拼包 ->
 * 解帧/处理 -> 需要时写回响应。
 * 返回：0 无完整帧或已处理；MODBUS_ERR_TRANSPORT 读/写失败；
 *       MODBUS_ERR_PARAM 参数非法。
 */
int modbus_server_tick(modbus_server_t *srv);

#ifdef __cplusplus
}
#endif

#include "modbus_server_svc.h"

#endif /* MODBUS_SERVER_H */
