#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - STM32F103CBT6 采集网关配置（二进制 config loader）
 *
 * 三类 loader（links / devices / model）注册到 gateway 核心层；
 * 二进制配置存放在 boot_kv（config 子系统）的三个 KV 键下，
 * 格式在本文件内定义。loader 自行创建字节流并调用
 * gateway_master_create / gateway_master_attach，物模型注册到
 * src/thing 的全局注册表。
 *
 * 二进制格式（简化版，后续可扩展字段）：
 *
 *   links_cfg_t   [1B count] + N × {
 *                  [1B  kind: 1=tcp 2=rtu]
 *                  [16B id]
 *                  [32B host / UART name]
 *                  [2B  port / uart baudrate]
 *                  [1B  uart_id / parity]
 *                  [1B  stop_bits]
 *                  [2B  timeout_ms]
 *                  [2B  gap_ms] }
 *
 *   devices_cfg_t [1B count] + N × {
 *                  [16B id]
 *                  [32B product_id]
 *                  [16B link_id]
 *                  [1B  address]
 *                  [2B  interval] }
 *
 *   model_cfg_t   [16B model id]
 *                 [2B  prop_count] + M × {
 *                  [32B key]
 *                  [1B  reg]
 *                  [2B  addr]
 *                  [1B  fmt]
 *                  [1B  le]
 *                  [1B  bit]
 *                  [1B  precision] }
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

/* 初始化：把 links/devices/model loader 注册到 gateway 核心层。
 * 不调用 gateway_load/start（f103cb 资源有限，运行由应用层决定）。 */
int app_gateway_init(void);

/* 释放 loader 创建的字节流（主站/设备由 gateway 核心层管理） */
void app_gateway_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
