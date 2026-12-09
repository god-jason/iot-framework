/*
 * can_stream.c - CAN/CAN-FD 字节流（hal_can 适配）
 *
 * 字节流视图：一帧的载荷按 len 摊平，未读完的部分留在 cs->rx 里，
 * 下次读继续；写方向始终以 tx_id 组一帧。
 */

#include "can_stream.h"

#include "hal_def.h"
#include "ros.h"

#include <string.h>

/* 单帧载荷上限：经典 CAN 8 字节，CAN-FD 最多 64 字节（字节流写接口一次最多一帧）。 */
#define CAN_STREAM_CLASSIC_MAX  8U
#define CAN_STREAM_FD_MAX       64U

/* ============================== 字节流回调 ============================== */

/*
 * 字节流读回调：把 CAN 帧载荷摊平后按 len 拷出。
 * 返回值遵循 stream_t 契约：>0 实际字节数；0 超时（本轮无数据）；
 * <0 未打开/参数错误/控制器错误/收到空帧。
 * 优先消费 cs->rx 中上一帧的剩余载荷，耗尽后才以 timeout_ms 调
 * hal_can_receive 取下一帧；dlc 会钳制到 rx 缓冲大小（64）。
 * 一帧可能大于 len，剩余部分留在 rx 中，下次读继续。
 * 空帧返回 -1 而非 0，避免上层把“无进展”当成超时反复空转。
 * 非重入：同一个 can_stream_t 不能并发读；是否阻塞由 timeout_ms 决定。
 */
static int cs_read(stream_t *s, void *buf, uint32_t len, uint32_t timeout_ms)
{
    can_stream_t *cs = (can_stream_t *)s;
    uint8_t *out = (uint8_t *)buf;

    if (cs == NULL || !cs->opened || cs->can == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }

    /* 当前帧还有剩余载荷：先拷完（一次可能读不完一帧） */
    if (cs->rx_pos < cs->rx_len) {
        uint32_t n = cs->rx_len - cs->rx_pos;

        if (n > len) {
            n = len;
        }
        memcpy(out, &cs->rx[cs->rx_pos], n);
        cs->rx_pos += n;
        return (int)n;
    }

    /* 缓冲空：按 stream_read 传入的超时等下一帧 */
    {
        hal_can_frame_t f;
        int rc = hal_can_receive(cs->can, &f, timeout_ms);

        if (rc == HAL_TIMEOUT) {
            return 0;                       /* 本轮无数据 */
        }
        if (rc != HAL_OK) {
            return -1;
        }
        cs->rx_id = f.id;
        cs->rx_len = (f.dlc > sizeof(cs->rx)) ? (uint32_t)sizeof(cs->rx)
                                              : (uint32_t)f.dlc;
        cs->rx_pos = 0U;
        if (cs->rx_len == 0U) {
            return -1;                      /* 空帧：避免死循环 */
        }
    }

    {
        uint32_t n = (cs->rx_len < len) ? cs->rx_len : len;

        memcpy(out, cs->rx, n);
        cs->rx_pos = n;
        return (int)n;
    }
}

/*
 * 字节流写回调：把 buf 按 tx_id 组装成“一帧”发出。
 * 返回实际发送的字节数（可能小于 len：经典 CAN 最多 8、FD 最多 64）；
 * len 为 0 返回 0；未打开/参数错误/发送失败返回 -1。
 * 只发一帧、不循环拆分，调用方需根据返回值处理剩余数据。
 * 发送等待上限为 cs->timeout_ms；非重入。
 */
static int cs_write(stream_t *s, const void *buf, uint32_t len)
{
    can_stream_t *cs = (can_stream_t *)s;
    hal_can_frame_t f;
    uint32_t max = cs->fd ? CAN_STREAM_FD_MAX : CAN_STREAM_CLASSIC_MAX;
    uint32_t n;

    if (cs == NULL || !cs->opened || cs->can == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    n = (len > max) ? max : len;            /* 一帧装不下：只发一帧，如实返回 */

    memset(&f, 0, sizeof(f));
    f.id = cs->tx_id;
    f.id_type = cs->id_type;
    f.frame_type = HAL_CAN_FRAME_DATA;
    f.dlc = (uint8_t)n;
    f.fd = cs->fd;
    memcpy(f.data, buf, n);

    return (hal_can_transmit(cs->can, &f, cs->timeout_ms) == HAL_OK) ? (int)n
                                                                     : -1;
}

/* stream_t close 适配：转调 can_stream_close，总是返回 0（关闭幂等）。 */
static int cs_close_cb(stream_t *s)
{
    can_stream_close((can_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

/*
 * 公共绑定逻辑：填充控制器指针、发送标识、超时与流回调表。
 * owns 决定 close 时是否 stop/deinit 控制器；fd 自动读取控制器配置，
 * 保证经典/FD 的单帧长度上限一致。
 * 清空接收帧状态（rx_len/rx_pos），避免复用同一结构体时读到旧帧数据。
 * 要求 can 非 NULL（由调用方保证）；不分配内存。
 */
static void cs_bind(can_stream_t *cs, hal_can_t *can, uint32_t tx_id,
                    hal_can_id_type_e id_type, uint32_t timeout_ms, bool owns)
{
    cs->can = can;
    cs->tx_id = tx_id;
    cs->id_type = id_type;
    cs->timeout_ms = timeout_ms;
    cs->owns = owns;
    cs->fd = can->config.enable_fd;
    cs->rx_len = 0U;
    cs->rx_pos = 0U;
    cs->opened = true;
    cs->base.read = cs_read;
    cs->base.write = cs_write;
    cs->base.close = cs_close_cb;
    cs->base.user = cs;
}

/*
 * 初始化并启动自有的 CAN 控制器，然后绑定为字节流。
 * 返回 0 成功；cs/cfg 为 NULL、hal_can_init/start 失败返回 -1。
 * start 失败时会回滚 deinit，避免控制器停留在半初始化状态。
 * 成功后 cs->owned 归本对象所有，close 时释放；不拷贝 cfg。
 */
int can_stream_open(can_stream_t *cs, const hal_can_config_t *cfg,
                    uint32_t tx_id, hal_can_id_type_e id_type,
                    uint32_t timeout_ms)
{
    if (cs == NULL || cfg == NULL) {
        return -1;
    }
    memset(cs, 0, sizeof(*cs));
    if (hal_can_init(&cs->owned, cfg) != HAL_OK) {
        return -1;
    }
    if (hal_can_start(&cs->owned) != HAL_OK) {
        (void)hal_can_deinit(&cs->owned);
        return -1;
    }
    cs_bind(cs, &cs->owned, tx_id, id_type, timeout_ms, true);
    return 0;
}

/*
 * 绑定一个已初始化并启动的外部控制器（不接管所有权，close 只解绑）。
 * 返回 0 成功；cs/can 为 NULL 返回 -1。
 * 注意：会 memset 整个 cs，若此前已 open 且 owns=true，将丢失自有控制器
 * 的释放入口；复用前应先 can_stream_close。
 */
int can_stream_attach(can_stream_t *cs, hal_can_t *can, uint32_t tx_id,
                      hal_can_id_type_e id_type, uint32_t timeout_ms)
{
    if (cs == NULL || can == NULL) {
        return -1;
    }
    memset(cs, 0, sizeof(*cs));
    cs_bind(cs, can, tx_id, id_type, timeout_ms, false);
    return 0;
}

/* 修改发送标识符（可在运行期切换，如响应不同从站）；cs 为 NULL 时忽略。 */
void can_stream_set_tx_id(can_stream_t *cs, uint32_t tx_id)
{
    if (cs != NULL) {
        cs->tx_id = tx_id;
    }
}

/* 查询是否已绑定并可用；cs 为 NULL 返回 false。 */
bool can_stream_opened(const can_stream_t *cs)
{
    return (cs != NULL) && cs->opened;
}

/*
 * 关闭流：仅当当前为 opened 状态时生效，可重复调用。
 * owns=true 时先 hal_can_stop + hal_can_deinit 释放控制器，再解绑；
 * attach 来的外部控制器只清指针，不影响其生命周期。
 * 不释放 cs 本身；rx 缓冲内容不清理（opened=false 已阻止后续读取）。
 */
void can_stream_close(can_stream_t *cs)
{
    if (cs == NULL || !cs->opened) {
        return;
    }
    if (cs->owns && cs->can != NULL) {
        (void)hal_can_stop(cs->can);
        (void)hal_can_deinit(cs->can);
    }
    cs->can = NULL;
    cs->opened = false;
    cs->owns = false;
}

/* ============================== 帧接口 ============================== */

/*
 * 直接发送一整帧（不经字节缓冲），保留 id/fd/dlc 等原始字段。
 * 返回 0 成功；未打开/参数错误/HAL 失败返回 -1；使用 cs->timeout_ms 等待。
 * 不修改调用方的 frame。
 */
int can_stream_send_frame(can_stream_t *cs, const hal_can_frame_t *frame)
{
    if (cs == NULL || !cs->opened || cs->can == NULL || frame == NULL) {
        return -1;
    }
    return (hal_can_transmit(cs->can, frame, cs->timeout_ms) == HAL_OK) ? 0
                                                                      : -1;
}

/*
 * 直接接收一整帧（不经字节缓冲）。
 * 返回 0 成功；1 表示超时（无帧，*frame 不变，用于与成功区分）；-1 错误。
 * 成功时同步更新 rx_id，便于随后通过 can_stream_rx_id 查询。
 */
int can_stream_recv_frame(can_stream_t *cs, hal_can_frame_t *frame)
{
    int rc;

    if (cs == NULL || !cs->opened || cs->can == NULL || frame == NULL) {
        return -1;
    }
    rc = hal_can_receive(cs->can, frame, cs->timeout_ms);
    if (rc == HAL_TIMEOUT) {
        return 1;                           /* 无帧（与"成功"区分） */
    }
    if (rc != HAL_OK) {
        return -1;
    }
    cs->rx_id = frame->id;
    return 0;
}

/* 返回最近一帧的标识符；未收到过或 cs 为 NULL 时返回 0。 */
uint32_t can_stream_rx_id(const can_stream_t *cs)
{
    return (cs != NULL) ? cs->rx_id : 0U;
}
