#ifndef MODBUS_MASTER_H
#define MODBUS_MASTER_H

/*
 * Modbus 主站：基于字节流（stream_t）完成一帧收发，
 * 内置请求组帧、响应解析、异常识别与统计。
 *
 * 一次事务流程：build_request -> modbus_write_frame -> modbus_read_frame
 *              -> parse_response -> 校验响应功能码 -> 提取数据区
 *              （见 modbus_master.c）。
 * 说明：本模块不感知串口/网络细节，RTU 与 TCP 仅由 mode 区分；
 *       字节流由应用提供（net_stream / uart_stream / file_stream 等）。
 */

#include "modbus.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    modbus_mode_e mode;         /* 传输模式：RTU 或 TCP */
    uint8_t address;            /* 从站地址 */
    uint16_t transaction_id;    /* TCP 事务号，自动递增 */
    uint32_t timeout_ms;        /* 单帧响应超时（毫秒） */
    uint32_t gap_ms;            /* RTU 帧间隔（3.5T），默认 MODBUS_RTU_GAP_MS */

    stream_t *io;               /* 字节流（应用提供：net_stream / uart_stream…） */

    /* 事务收发缓冲：放在实例里，避免占用调用方栈（各 260B） */
    uint8_t req[MODBUS_TCP_MAX_ADU];
    uint8_t rsp[MODBUS_TCP_MAX_ADU];

    /* 统计 */
    uint32_t request_count;     /* 已发起的请求总数 */
    uint32_t error_count;       /* 链路/帧/异常响应累计错误数 */
} modbus_master_t;

/*
 * 初始化主站。
 * 参数：master 主站对象；mode RTU/TCP；address 默认从站地址；io 字节流
 *       （可传 NULL，稍后用 modbus_master_set_stream 设置）；timeout_ms 超时时间。
 * 返回：0 成功；MODBUS_ERR_PARAM 表示 master 为空。
 */
int modbus_master_init(modbus_master_t *master, modbus_mode_e mode, uint8_t address,
                       stream_t *io, uint32_t timeout_ms);

/* 运行时替换字节流（常用于链路切换）。 */
void modbus_master_set_stream(modbus_master_t *master, stream_t *io);

/* 运行时修改响应超时（毫秒）。 */
void modbus_master_set_timeout(modbus_master_t *master, uint32_t timeout_ms);

/* 运行时修改 RTU 帧间隔（毫秒，3.5 字符时间）。 */
void modbus_master_set_gap(modbus_master_t *master, uint32_t gap_ms);

/* 运行时修改从站地址。 */
void modbus_master_set_address(modbus_master_t *master, uint8_t address);

/* 读：bits 为按位打包缓冲（长度 >= (qty+7)/8）；regs 为 qty 个 uint16。
 * 返回 0 成功；负值见 MODBUS_ERR_*；正值表示 Modbus 异常码。 */

/*
 * 读线圈（FC01）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..2000）；bits 输出位缓冲。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_read_coils(modbus_master_t *master, uint16_t addr, uint16_t qty,
                             uint8_t *bits);

/*
 * 读离散输入（FC02）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..2000）；bits 输出位缓冲。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_read_discrete(modbus_master_t *master, uint16_t addr, uint16_t qty,
                                uint8_t *bits);

/*
 * 读保持寄存器（FC03）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..125）；regs 输出数组。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_read_holding(modbus_master_t *master, uint16_t addr, uint16_t qty,
                               uint16_t *regs);

/*
 * 读输入寄存器（FC04）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..125）；regs 输出数组。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_read_input(modbus_master_t *master, uint16_t addr, uint16_t qty,
                             uint16_t *regs);

/* 写：单点 / 多点（bits 为按位打包缓冲） */

/*
 * 写单个线圈（FC05）。
 * 参数：master 主站；addr 线圈地址；on 非 0 写 ON（0xFF00），0 写 OFF。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_write_coil(modbus_master_t *master, uint16_t addr, uint8_t on);

/*
 * 写单个保持寄存器（FC06）。
 * 参数：master 主站；addr 寄存器地址；value 16 位写入值。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_write_reg(modbus_master_t *master, uint16_t addr, uint16_t value);

/*
 * 写多个线圈（FC0F）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..1968）；bits 按位打包数据。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_write_coils(modbus_master_t *master, uint16_t addr, uint16_t qty,
                              const uint8_t *bits);

/*
 * 写多个保持寄存器（FC10）。
 * 参数：master 主站；addr 起始地址；qty 数量（1..123）；regs 寄存器数组。
 * 返回：0 成功；负值为本地错误；正值为从站异常码。
 */
int modbus_master_write_regs(modbus_master_t *master, uint16_t addr, uint16_t qty,
                             const uint16_t *regs);

#ifdef __cplusplus
}
#endif

#endif /* MODBUS_MASTER_H */
