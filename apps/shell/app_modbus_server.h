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
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 每帧处理回调（在服务任务上下文执行）。
 *   in/in_len  : 一条完整 ADU（MBAP + PDU）；
 *   out/cap    : 响应缓冲（容量 cap 字节）；
 *   conn_data  : 该连接私有数据（大小由 start 的 conn_data_size 指定）；
 *   user       : start 传入的上下文。
 * 返回响应长度（>= MODBUS_TCP_MBAP_LEN），0 表示不回复。
 * 事务标识由服务端回填，回调只需生成 MBAP + PDU。
 */
typedef uint32_t (*app_modbus_server_fn)(const uint8_t *in, uint32_t in_len,
                                         uint8_t *out, uint32_t out_cap,
                                         void *conn_data, void *user);

/*
 * 启动 TCP 服务。
 *   port           : 监听端口；
 *   max_clients    : 最大并发主站数（1..16）；
 *   conn_data_size : 每连接私有数据大小（0 表示不需要），由 ros_mem 分配；
 *   handler/user   : 帧处理回调与上下文。
 * 返回 : 0 成功；-1 参数错误或资源不足。
 */
int app_modbus_server_start(uint16_t port, uint32_t max_clients,
                            uint32_t conn_data_size,
                            app_modbus_server_fn handler, void *user);

#ifdef __cplusplus
}
#endif

#endif /* APP_MODBUS_SERVER_H */
