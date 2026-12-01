#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - STM32F407VE 采集网关 JSON loader
 *
 * 与 apps/shell/app_gateway.c 等价：
 *   - 读 VFS 下 <dir>/links.json、devices.json、{product_id}.json
 *   - 通过 gateway_register_*_loader 注册到核心层
 *
 * f407ve 由 gateway_cmd（gw load/start）触发网关运行，
 * app_gateway_init() 在 app_cmd_register 或 app_main 启动时调用。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 注册 loader callback（必须在 gateway_load 之前调用） */
int  app_gateway_init(void);

/* 预留：当前无释放逻辑 */
void app_gateway_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
