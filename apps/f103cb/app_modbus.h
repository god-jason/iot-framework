#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - STM32F103CBT6 Modbus RTU 从站（UART1，9600 8N1）
 *
 * 物理层：UART1（PA9/PA10），9600 8N1；从站地址默认 1（来自 modbus_cfg_t）。
 * 协议：Modbus RTU，支持 FC03（读保持寄存器）、FC06（写单寄存器）、
 *       FC10（写多寄存器）；其它功能码返回异常 01。
 *
 * 保持寄存器映射（地址为 0 基）由 src/config 的注册表决定：
 *   每个配置项从 config_item_t.register_address 开始，按结构体原始内存
 *   映射 (size + 1) / 2 个寄存器；寄存器值即结构体对应的 16 位单元
 *   （ARM 小端，低字节在前；字符串按双字符成对存放）。
 *   当前注册项（见 app_config_init）：
 *     modbus_cfg_t  0x0000~0x0007  从站参数 16 字节
 *       0x0002 从站地址，0x0004/0x0005 波特率（低/高 16 位），
 *       0x0006 低字节校验、高字节停止位
 *     master_cfg_t  0x0100~0x014D  平台参数 156 字节
 *       0x0102 host，0x0112 port，0x0113 device_id，0x0127 model_id，
 *       0x013B model_secret，0x014B keepalive，0x014C clean_session
 *   未命中任何配置项的地址：读返回 0，写回异常 03；
 *   每项前 4 字节（magic）只读，写入会被拒绝。
 *
 * 写寄存器后立即保存到 KV（fkv 追加记录），因此频繁写字符串会加快 Flash
 * 磨损；调试阶段够用，后续可改成“写脏标记 + 定时保存”。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化从站并创建接收任务（需先完成 app_uart_init / app_config_init） */
void app_modbus_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_H */
