/*
 * modbus_stream.c - Modbus 字节流收发（stream_t <-> ADU）
 *
 * 主站与从站共用：
 *   - TCP：MBAP 头 6 字节，再按长度域补齐剩余字节（长度域 = unit + PDU）；
 *   - RTU：首字节等到响应超时，之后按字节间隔（3.5 字符时间）判定帧尾。
 *
 * 依赖流的可选能力 set_timeout：读后续字节时把等待时间切到帧间隔，
 * 读完整帧后恢复为响应超时；流未实现该能力时退化为"沿用流当前超时"。
 */

#include "modbus.h"

/* 读满 len 字节；0 成功，负值失败（超时或读错） */
static int read_exact(stream_t *io, uint8_t *buf, uint32_t len)
{
    uint32_t got = 0U;

    while (got < len) {
        int n = stream_read(io, buf + got, len - got);

        if (n > 0) {
            got += (uint32_t)n;
            continue;
        }
        /* n == 0：本轮等待超时仍无数据；n < 0：流已关闭/出错 */
        return MODBUS_ERR_TRANSPORT;
    }
    return 0;
}

/* 写出一帧 ADU；返回写入字节数，负值失败 */
int modbus_write_frame(stream_t *io, const uint8_t *adu, uint32_t len)
{
    int n;

    if (io == NULL || adu == NULL || len == 0U) {
        return MODBUS_ERR_PARAM;
    }
    n = stream_write(io, adu, len);
    if (n != (int)len) {
        return MODBUS_ERR_TRANSPORT;
    }
    return n;
}

/*
 * 从字节流读一帧 Modbus ADU。
 * 参数：mode 传输模式；io 字节流；rx/cap 接收缓冲及容量；out_len 输出帧长；
 *       timeout_ms 等待响应（首字节）的超时；gap_ms RTU 帧间隔（3.5T）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_TRANSPORT 超时/读失败；
 *       MODBUS_ERR_FRAME 帧长不足（RTU 至少 4 字节）。
 */
int modbus_read_frame(modbus_mode_e mode, stream_t *io, uint8_t *rx, uint32_t cap,
                      uint32_t *out_len, uint32_t timeout_ms, uint32_t gap_ms)
{
    uint32_t len;
    int n;

    if (io == NULL || rx == NULL || out_len == NULL || cap < 5U) {
        return MODBUS_ERR_PARAM;
    }
    if (gap_ms == 0U) {
        gap_ms = MODBUS_RTU_GAP_MS;
    }

    if (mode == MODBUS_TCP) {
        uint32_t need;

        /* MBAP 头 6 字节：tid(2) + pid(2) + len(2) */
        (void)stream_set_timeout(io, timeout_ms);
        if (read_exact(io, rx, 6U) != 0) {
            return MODBUS_ERR_TRANSPORT;
        }
        need = 6U + modbus_get_be16(&rx[4]);       /* 长度域 = unit + PDU */
        if (need > cap || need < 6U) {
            return MODBUS_ERR_TRANSPORT;           /* 长度域非法 */
        }
        if (need > 6U && read_exact(io, rx + 6U, need - 6U) != 0) {
            return MODBUS_ERR_TRANSPORT;
        }
        *out_len = need;
        return 0;
    }

    /* RTU：首字节用响应超时，后续字节用帧间隔判帧尾 */
    (void)stream_set_timeout(io, timeout_ms);
    n = stream_read(io, rx, 1U);
    if (n <= 0) {
        return MODBUS_ERR_TRANSPORT;
    }
    len = 1U;

    (void)stream_set_timeout(io, gap_ms);
    while (len < cap) {
        n = stream_read(io, rx + len, 1U);
        if (n < 0) {
            return MODBUS_ERR_TRANSPORT;
        }
        if (n == 0) {
            break;                                  /* 帧间隔到：帧结束 */
        }
        len++;
    }
    (void)stream_set_timeout(io, timeout_ms);      /* 恢复响应超时 */

    if (len < 4U) {
        return MODBUS_ERR_FRAME;                   /* 至少 地址+功能码+CRC */
    }
    *out_len = len;
    return 0;
}
