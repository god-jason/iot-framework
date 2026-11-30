/*
 * can_stream.h - CAN/CAN-FD 字节流（hal_can 适配）
 *
 * CAN 是"报文"而非字节流，这里做两种粒度的封装：
 *   1) 帧接口：can_stream_send_frame / can_stream_recv_frame（推荐，
 *      可拿到 id / fd / dlc）；
 *   2) 字节流接口：stream_read / stream_write（把一帧载荷摊平，
 *      跨帧自动续读；写时按 tx_id 组帧，长度上限 8（经典）/ 64（FD））。
 *
 * 读语义：
 *   - 当前帧还有剩余载荷 → 直接拷出；
 *   - 没有剩余 → 阻塞等一帧（最多 timeout_ms），超时返回 0；
 *   - 控制器错误 / 未打开返回 -1。
 * 写语义：返回本帧实际发送的字节数（可能小于 len，因为一帧装不下）。
 *
 * 只有带 CAN 控制器的平台才编入本文件（HAL 无实现时切开）。
 */

#ifndef CAN_STREAM_H
#define CAN_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "hal_can.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t  base;            /* 必须是第一个成员（便于强转） */
    hal_can_t *can;            /* 指向的控制器（自有或外部嵌入） */
    hal_can_t  owned;          /* can_stream_open 时使用 */
    bool       owns;           /* close 时是否 hal_can_stop/deinit */
    uint32_t   tx_id;          /* 发送用标识符 */
    uint32_t   rx_id;          /* 最近一帧的标识符 */
    hal_can_id_type_e id_type; /* 标准/扩展帧 */
    bool       fd;             /* 是否按 CAN-FD 组帧 */
    uint32_t   timeout_ms;     /* 收/发单帧等待上限 */
    uint8_t    rx[64];         /* 当前帧未读完的载荷 */
    uint32_t   rx_len;
    uint32_t   rx_pos;
    bool       opened;
} can_stream_t;

/*
 * 初始化并启动 CAN 控制器（hal_can_init + hal_can_start）。
 * tx_id / id_type 决定写方向组帧；timeout_ms 为单帧收发上限。
 * 返回 0 成功；-1 参数非法或 HAL 失败。
 */
int  can_stream_open(can_stream_t *cs, const hal_can_config_t *cfg,
                     uint32_t tx_id, hal_can_id_type_e id_type,
                     uint32_t timeout_ms);

/* 嵌入已初始化并启动的控制器（不接管所有权，close 只解绑） */
int  can_stream_attach(can_stream_t *cs, hal_can_t *can, uint32_t tx_id,
                       hal_can_id_type_e id_type, uint32_t timeout_ms);

void can_stream_set_tx_id(can_stream_t *cs, uint32_t tx_id);
void can_stream_set_timeout(can_stream_t *cs, uint32_t timeout_ms);

bool can_stream_opened(const can_stream_t *cs);

/* 关闭（可重复调用）；外部嵌入的控制器只解绑 */
void can_stream_close(can_stream_t *cs);

/* 取 stream_t 接口（字节流视图） */
stream_t *can_stream_io(can_stream_t *cs);

/* ---------------- 帧接口 ---------------- */

/* 发送一整帧；返回 0 成功，<0 失败 */
int can_stream_send_frame(can_stream_t *cs, const hal_can_frame_t *frame);

/*
 * 接收一整帧（不经过字节缓冲）；返回 0 成功，>0 无增量含义，
 * HAL 语义映射：超时返回 1（*frame 不变），错误返回 -1。
 */
int can_stream_recv_frame(can_stream_t *cs, hal_can_frame_t *frame);

/* 最近一帧的标识符（读接口用） */
uint32_t can_stream_rx_id(const can_stream_t *cs);

#ifdef __cplusplus
}
#endif

#endif /* CAN_STREAM_H */
