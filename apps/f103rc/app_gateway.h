#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - STM32F103CBT6 采集网关入口
 *
 * 配置存放在 boot_kv（config 子系统）：
 *   gw.links    link_t[] 二进制块（count + items）
 *   gw.devices  device_t[] 二进制块（count + items）
 *   gw.model<id> 物模型 JSON 文本（如 gw.model1）
 *
 * 解析、主站创建、设备挂载由 src/gateway 统一完成；本模块只做初始化。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* KV 字符串键：与 app_config.h 的 cfg.* 同一命名空间 */
#define APP_CFG_KEY_GW_LINKS      "gw.links"
#define APP_CFG_KEY_GW_DEVICES    "gw.devices"
#define APP_CFG_KEY_GW_MODEL1     "gw.model1"
#define APP_CFG_KEY_GW_MODEL2     "gw.model2"
#define APP_CFG_KEY_GW_MODEL3     "gw.model3"

/* 初始化并启动 gateway（加载配置、创建主站、挂载设备、启动采集） */
int app_gateway_init(void);

/* 停止并释放主站、设备、字节流与模型 */
void app_gateway_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
