#ifndef APP_MODBUS_SERVER_H
#define APP_MODBUS_SERVER_H

/*
 * app_modbus_server.h - 基于 src/net 的 Modbus TCP 服务端
 *
 * 只负责传输层：
 *   - 监听端口（net_listen）；
 *   - 等待多路连接可读（net_select），接受新主站（net_accept）；
 *   - 按 MBAP 长度域组帧，回调应用层处理；
 *   - 回发响应并回显事务标识（TID）。
 *
 * 每个连接拥有独立的接收/发送缓冲与应用私有数据（conn_data），
 * 多个主站可同时接入，互不影响。
 *
 * 支持多实例：配置服务(502) 与网关模拟设备(15020)可以同时运行。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 每帧处理回调（在服务任务上下文执行）。
 *   in/in_len  : 一条完整 ADU（MBAP + PDU）；
 *   out/cap    : 响应缓冲（容量 cap 字节）；
 *   conn_data  : 该连接私有数据（大小由 open 的 conn_data_size 指定）；
 *   user       : open 传入的上下文。
 * 返回响应长度（>= MODBUS_TCP_MBAP_LEN），0 表示不回复。
 * 事务标识由服务端回填，回调只需生成 MBAP + PDU。
 */
typedef uint32_t (*app_modbus_server_fn)(const uint8_t *in, uint32_t in_len,
                                         uint8_t *out, uint32_t out_cap,
                                         void *conn_data, void *user);

/* 服务实例（不透明） */
typedef struct app_modbus_server app_modbus_server_t;

/*
 * 创建并启动一个 TCP 服务。
 *   port           : 监听端口；
 *   max_clients    : 最大并发主站数（1..16）；
 *   conn_data_size : 每连接私有数据大小（0 表示不需要），由 ros_mem 分配；
 *   handler/user   : 帧处理回调与上下文。
 * 返回 : 实例句柄；NULL 表示参数错误或资源不足。
 */
app_modbus_server_t *app_modbus_server_open(uint16_t port, uint32_t max_clients,
                                            uint32_t conn_data_size,
                                            app_modbus_server_fn handler,
                                            void *user);

/* 停止服务并释放实例（可传 NULL） */
void app_modbus_server_close(app_modbus_server_t *srv);

/*
 * 兼容接口：单实例（全局唯一）。
 *   port/max_clients/conn_data_size/handler/user 含义同上。
 * 返回 : 0 成功；-1 失败（已有实例或参数错误）。
 */
int app_modbus_server_start(uint16_t port, uint32_t max_clients,
                            uint32_t conn_data_size,
                            app_modbus_server_fn handler, void *user);

/* 停止兼容接口创建的实例 */
void app_modbus_server_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_SERVER_H */
