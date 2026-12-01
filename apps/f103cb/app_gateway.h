#ifndef APP_GATEWAY_H
#define APP_GATEWAY_H

/*
 * app_gateway.h - STM32F103CBT6 采集网关配置（二进制 config loader）
 *
 * 三类 loader（links / devices / model）注册到 gateway 核心层；
 * 二进制配置存放在 boot_kv（config 子系统）的三个 KV 键下，
 * 格式在本文件内定义。shell 端的 JSON loader 与之对应，
 * 但两端走同一个 gateway 核心层（gateway_master_add /
 * gateway_dev_add / gateway_model_from_var）。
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
 *                  [48B product_id]
 *                  [16B link_id]
 *                  [1B  address]
 *                  [4B  period_ms] }
 *
 *   model_cfg_t   [16B product_id]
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

/* KV 键：与 app_config.h 的 CFG2/CFG3 对齐，这里用 CFG4/CFG5/CFG6 */
#define APP_CFG_KEY_GW_LINKS      0x43464734U     /* 'CFG4' */
#define APP_CFG_KEY_GW_DEVICES    0x43464735U     /* 'CFG5' */
#define APP_CFG_KEY_GW_MODEL      0x43464736U     /* 'CFG6' */
#define APP_CFG_KEY_GW_MODEL2     0x43464737U     /* 'CFG7' */
#define APP_CFG_KEY_GW_MODEL3     0x43464738U     /* 'CFG8' */

/* 初始化：注册 loader callback。不调用 gateway_load/start
 * （f103cb 资源有限，网关运行由应用层决定） */
int app_gateway_init(void);

/* 触发完整 gateway_load（依次调 links/devices/model loader） */
int app_gateway_load(void);

/* 启动网关采集 */
int app_gateway_start(void);

/* 停止网关 */
void app_gateway_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GATEWAY_H */
