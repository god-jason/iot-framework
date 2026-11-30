/*
 * gateway_master.h - 主站（一条链路 + 其下的设备）
 *
 * 网关可有多个主站：
 *   - Modbus RTU 主站：一个串口下挂多个从站；
 *   - Modbus TCP 主站：一个连接下挂多个从站（同网关/网桥后面）。
 *
 * 每个主站持有：
 *   link : UART/TCP 统一字节流（gateway_link）
 *   mb   : Modbus 主站对象（帧层复用 src/modbus）
 *   devs : vec_t<gateway_dev_t>，该主站下的设备
 */

#ifndef GATEWAY_MASTER_H
#define GATEWAY_MASTER_H

#include <stdint.h>
#include <stdbool.h>

#include "var.h"
#include "vec.h"
#include "gateway_config.h"
#include "gateway_link.h"
#include "gateway_dev.h"
#include "modbus_master.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct gateway_master {
    char            id[GATEWAY_ID_MAX];
    gateway_link_t       link;
    modbus_master_t mb;
    vec_t           devs;                 /* gateway_dev_t */
    uint32_t        polls;
    uint32_t        errors;
} gateway_master_t;

/* 主站表（全局单例） */
uint32_t     gateway_master_count(void);
gateway_master_t *gateway_master_at(uint32_t index);
gateway_master_t *gateway_master_find(const char *id);

/* 解析 links[] 元素并追加主站；成功返回主站指针 */
gateway_master_t *gateway_master_add(const var_t *obj);

/* 打开/关闭全部主站链路 */
int  gateway_master_open_all(void);
void gateway_master_close_all(void);

/* 清空全部主站（释放设备、值表、模型引用、vec） */
void gateway_master_reset(void);

/*
 * 读一段寄存器/线圈（reg 为 GATEWAY_REG_*）。
 * 返回 0 成功；<0 传输/协议错误；>0 从站异常码。
 */
int  gateway_master_read(gateway_master_t *m, uint8_t addr, uint8_t reg, uint16_t start,
                    uint16_t count, uint16_t *regs, uint8_t *bits);

/* 写单个寄存器（FC06） */
int  gateway_master_write_reg(gateway_master_t *m, uint8_t addr, uint16_t reg_addr,
                         uint16_t value);

#ifdef __cplusplus
}
#endif

#endif /* GATEWAY_MASTER_H */
