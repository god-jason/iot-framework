#ifndef APP_MODBUS_H
#define APP_MODBUS_H

/*
 * app_modbus.h - PC Shell 的 Modbus TCP 从站（监听 502 端口）
 *
 * 传输层：TCP，服务端监听 0.0.0.0:502，可同时接入多个 Modbus TCP 主站；
 *         每个连接独立收发缓冲，互不影响。
 *         监听/接入/多路等待由 app_modbus_server.c 使用 src/net 封装实现。
 * 协议：Modbus TCP（MBAP 封装），支持 FC03（读保持寄存器）、FC06（写单
 *       寄存器）、FC10（写多寄存器）；其它功能码返回异常 01。
 *
 * 保持寄存器映射由 src/config 的注册表决定：
 *   每个配置项从 config_item_t.register_address 开始，按结构体原始内存
 *   映射 (size + 1) / 2 个寄存器；寄存器值即结构体对应的 16 位单元
 *   （小端，低字节在前；字符串按双字符成对存放）。
 *   当前注册项（见 app_config_init）：
 *     modbus_cfg_t  0x0000~0x0007  从站参数 16 字节
 *       0x0002 单元标识（unit id），0x0004/0x0005 波特率，0x0006 校验/停止位
 *     master_cfg_t  0x0100~0x014D  平台参数 156 字节
 *       0x0102 host，0x0112 port，0x0113 device_id，0x0127 model_id，
 *       0x013B model_secret，0x014B keepalive，0x014C clean_session
 *   未命中任何配置项的地址：读返回 0，写回异常 03；
 *   每项前 4 字节（magic）只读，写入会被拒绝。
 *
 * TCP 请求的单元标识按请求原样接受并回显；响应的事务标识同样回显请求值。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 TCP 服务：绑定 502 端口并创建服务任务（需先完成 app_config_init） */
void app_modbus_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_H */
