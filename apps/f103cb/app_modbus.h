#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - STM32F103CBT6 Modbus RTU 从站（UART1，9600 8N1）
 *
 * 物理层：UART1（PA9/PA10），9600 8N1；从站地址默认 1（来自 modbus_cfg_t）。
 * 协议：Modbus RTU，支持 FC03（读保持寄存器）、FC06（写单寄存器）、
 *       FC10（写多寄存器）；其它功能码返回异常 01。
 *
 * 保持寄存器映射（地址为 0 基）：
 *   0x0000        只读：协议版本（0x0100）
 *   0x0001        从站地址 1..247（写入后立即生效并保存）
 *   0x0002        波特率（保存，重启生效；当前固定 9600）
 *   0x0003        校验 0=无 1=偶 2=奇（保存，重启生效）
 *   0x0004        停止位 0=1 位 1=2 位（保存，重启生效）
 *   0x0010        master 端口
 *   0x0011        master keepalive 秒
 *   0x0012        master clean_session（0/1）
 *   0x0020~0x003F master host，16 个寄存器 = 32 字符（大端，高字节在前）
 *   0x0040~0x0053 master device_id，20 个寄存器 = 40 字符
 *   0x0060~0x0073 master model_id，20 个寄存器 = 40 字符
 *   0x0080~0x008F master model_secret，16 个寄存器 = 32 字符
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
