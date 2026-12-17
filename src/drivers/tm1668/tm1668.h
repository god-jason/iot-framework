#ifndef TM1668_H
#define TM1668_H

/*
 * TM1668 数码管 + 按键扫描驱动（3 线 GPIO：CS(STB) / CLK / DAT(DIO)，软件时序）。
 *
 * 显存由调用方提供：芯片显存为 14 字节，按“自增地址”方式整块写入；
 * 通常每 2 字节对应一组数码管（首字节为 8 段，次字节为第 9/10 段）。
 * 段码写入显存后需调用 tm1668_show 才会显示。
 *
 * 按键：一次读 5 字节矩阵，位为 1 表示按下（与 lhz-stm8 的 display_key.c 一致）。
 */

#include "hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 显存字节数（芯片固定 14 字节，0xC0 起自增写） */
#define TM1668_RAM_SIZE     14U
/* 每次读按键返回的字节数 */
#define TM1668_KEY_BYTES    5U

typedef struct {
    uint16_t cs;            /* 片选 STB */
    uint16_t clk;           /* 时钟 */
    uint16_t dat;           /* 数据（双向 DIO） */

    uint8_t *ram;           /* 显存，长度 >= ram_len */
    size_t   ram_len;       /* 常用 TM1668_RAM_SIZE */

    uint8_t pulse_width;    /* 显示脉宽 0..7，对应 1/16 ~ 14/16（0x88..0x8F） */
} tm1668_config_t;

typedef struct {
    tm1668_config_t config;
    bool initialized;
} tm1668_handle_t;

int tm1668_init(tm1668_handle_t *handle, const tm1668_config_t *config);
int tm1668_deinit(tm1668_handle_t *handle);

/* 清空显存并立即刷新 */
int tm1668_clear(tm1668_handle_t *handle);

/* 把显存整块写入芯片并打开显示 */
int tm1668_show(tm1668_handle_t *handle);

/* 修改显存中的一个字节（段码），需 show 后生效；pos 越界返回 HAL_INVALID_PARAM */
int tm1668_draw_byte(tm1668_handle_t *handle, uint8_t pos, uint8_t segment);

/* 读按键矩阵：keys 长度 >= count，count 取 1..TM1668_KEY_BYTES */
int tm1668_read_keys(tm1668_handle_t *handle, uint8_t *keys, size_t count);

/* 开关显示（关闭后显存内容保留） */
int tm1668_set_display(tm1668_handle_t *handle, bool on);

/* 设置显示脉宽 0..7 并立即生效 */
int tm1668_set_pulse_width(tm1668_handle_t *handle, uint8_t pulse_width);

#ifdef __cplusplus
}
#endif

#endif /* TM1668_H */
