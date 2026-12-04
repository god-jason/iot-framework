#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - STM32F407VE 采集网入口
 *
 * 与 apps/shell 等价：网关从 VFS 读取 <dir>/links.json、devices.json、
 * {pid}.json，解析与挂载由 src/gateway 完成。
 *
 * f407ve 由 gateway_cmd（gw load/start）触发网关运行，
 * app_gateway_init() 在 app_cmd_register 或 app_main 启动时调用。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 gateway（不触发加载/采集） */
int  app_gateway_init(void);

/* 停止并释放主站、设备、字节流与模型 */
void app_gateway_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
