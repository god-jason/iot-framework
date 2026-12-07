/*
 * modbus_server_io.c - 从站手动实例：绑定字节流，tick 内拼包/拆包
 *
 * 适用于虚拟通道、TCP 连接等任意 stream_t。调用方周期调用
 * modbus_server_tick()：取走已就绪字节，按帧间静默判定帧尾，处理后写回响应。
 * 单例服务（modbus_server_svc.c）也用同一实现驱动内部 UART 流。
 */

#include "modbus_server.h"

#include "ros.h"

#include <string.h>

/* 在公开实例之后附加收发缓冲，create 时一次分配 */
typedef struct {
    modbus_server_t srv;                    /* 必须是第一个成员 */
    uint8_t rx[MODBUS_SERVER_RX_MAX];
    uint8_t tx[MODBUS_RTU_MAX_ADU];
} modbus_server_io_t;

modbus_server_t *modbus_server_create(stream_t *io)
{
    modbus_server_io_t *inst;

    if (io == NULL) {
        return NULL;
    }
    inst = (modbus_server_io_t *)ros_mem_calloc(1U, sizeof(*inst));
    if (inst == NULL) {
        return NULL;
    }
    modbus_server_register_init(&inst->srv, 1U);
    inst->srv.io = io;
    inst->srv.rx = inst->rx;
    inst->srv.tx = inst->tx;
    return &inst->srv;
}

void modbus_server_destroy(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    modbus_server_register_deinit(srv);
    ros_mem_free(srv);                      /* srv 为分配块首地址 */
}

/*
 * 非阻塞处理：收齐本轮数据 -> 帧间静默判帧 -> 处理 -> 回复。
 * 返回：0 无完整帧或已处理；MODBUS_ERR_TRANSPORT 读/写失败；
 *       MODBUS_ERR_PARAM 实例未绑定流或缓冲。
 */
int modbus_server_tick(modbus_server_t *srv)
{
    if (srv == NULL || srv->io == NULL || srv->rx == NULL || srv->tx == NULL) {
        return MODBUS_ERR_PARAM;
    }

    /* 1) 取走流中已就绪的字节（不等待） */
    for (;;) {
        uint32_t room = MODBUS_SERVER_RX_MAX - srv->rx_len;
        int n;

        if (room == 0U) {
            /* 超长帧：丢弃当前内容，重新组帧 */
            srv->rx_len = 0U;
            room = MODBUS_SERVER_RX_MAX;
        }
        n = stream_read(srv->io, srv->rx + srv->rx_len, room, STREAM_NO_WAIT);
        if (n < 0) {
            srv->rx_len = 0U;
            return MODBUS_ERR_TRANSPORT;
        }
        if (n == 0) {
            break;
        }
        srv->rx_len += (uint32_t)n;
        srv->rx_last_ms = ros_tick_get();
        if (srv->rx_len >= MODBUS_SERVER_RX_MAX) {
            break;                          /* 缓冲已满，等静默后处理 */
        }
    }

    /* 2) 帧间静默达到阈值即认为一帧结束 */
    if (srv->rx_len == 0U ||
        (ros_tick_get() - srv->rx_last_ms) < srv->gap_ms) {
        return 0;
    }

    /* 3) 解帧/处理；非法帧或非本机地址直接丢弃 */
    if (srv->rx_len >= 4U) {
        uint32_t out_len = 0U;

        if (modbus_server_poll(srv, srv->rx, srv->rx_len,
                               srv->tx, MODBUS_RTU_MAX_ADU, &out_len) == 0 &&
            out_len > 0U) {
            if (stream_write(srv->io, srv->tx, out_len) != (int)out_len) {
                srv->rx_len = 0U;
                return MODBUS_ERR_TRANSPORT;
            }
        }
    }
    srv->rx_len = 0U;
    return 0;
}
