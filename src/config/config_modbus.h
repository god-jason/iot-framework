/*
 * config_modbus.h - 配置项到 Modbus 保持寄存器的映射回调
 *
 * 把整段保持寄存器按已注册配置项的 register_address + size 映射到配置
 * 结构体：读直接返回结构体字节，写命中后立即回存配置后端。
 * 两个回调可直接用于 modbus_reg_range_t 的 read_cb / write_cb。
 */

#ifndef CONFIG_MODBUS_H
#define CONFIG_MODBUS_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* FC03：读配置寄存器；未命中已注册配置项的地址返回 0 */
int config_modbus_read_regs(uint16_t addr, uint16_t *values, uint16_t qty,
                            void *user);

/* FC06/FC10：写配置寄存器；命中项后整体写回配置后端 */
int config_modbus_write_regs(uint16_t addr, const uint16_t *values,
                             uint16_t qty, void *user);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_MODBUS_H */
