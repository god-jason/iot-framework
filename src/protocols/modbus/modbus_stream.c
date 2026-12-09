/*
 * modbus_stream.c - Modbus RTU 字节流收发（stream_t <-> ADU）
 *
 * 主站与从站共用：首字节等到响应超时，之后按字节间隔（3.5 字符时间）判定帧尾。
 *
 * 等待时间直接通过 stream_read 的 timeout 参数传入：首字节用响应超时，
 * 后续字节用帧间隔，不再依赖流的动态超时设置。
 */

#include "modbus.h"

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
 * 从字节流读一帧 Modbus RTU ADU。
 * 参数：io 字节流；rx/cap 接收缓冲及容量；out_len 输出帧长；
 *       timeout_ms 等待响应（首字节）的超时；gap_ms RTU 帧间隔（3.5T）。
 * 返回：0 成功；MODBUS_ERR_PARAM 参数非法；MODBUS_ERR_TRANSPORT 超时/读失败；
 *       MODBUS_ERR_FRAME 帧长不足（RTU 至少 4 字节）。
 */
int modbus_read_frame(stream_t *io, uint8_t *rx, uint32_t cap,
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

    /* 首字节用响应超时，后续字节用帧间隔判帧尾 */
    n = stream_read(io, rx, 1U, timeout_ms);
    if (n <= 0) {
        return MODBUS_ERR_TRANSPORT;
    }
    len = 1U;

    while (len < cap) {
        n = stream_read(io, rx + len, 1U, gap_ms);
        if (n < 0) {
            return MODBUS_ERR_TRANSPORT;
        }
        if (n == 0) {
            break;                                  /* 帧间隔到：帧结束 */
        }
        len++;
    }

    if (len < 4U) {
        return MODBUS_ERR_FRAME;                   /* 至少 地址+功能码+CRC */
    }
    *out_len = len;
    return 0;
}
