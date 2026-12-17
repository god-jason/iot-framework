#ifndef APP_DISPLAY_KEY_H
#define APP_DISPLAY_KEY_H

/*
 * app_display_key.h - TM1668 数码管显存与 4 键面板
 *
 * 面板键位（沿用 lhz-stm8 的矩阵映射）：
 *   SET / ADD / DEC / FAN
 * 扫描任务 20ms 一次：去抖 2 次，按下沿产生一次事件并短鸣，同时累计按住时长
 * （供长按判断，例如长按 FAN 切换手动风扇）。
 *
 * 显存 14 字节，ram[0] 为指示灯字节，偶数地址 4/6/8/10 为四位数字。
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_KEY_NONE = 0,
    APP_KEY_SET,
    APP_KEY_ADD,
    APP_KEY_DEC,
    APP_KEY_FAN
} app_key_e;

/* 七段码（bit0=a … bit6=g，bit1=小数点），索引 0..9 */
extern const uint8_t app_seg_digits[10];

/* 指示灯位（显存 ram[0]） */
#define APP_LED_FAULT       0x01U
#define APP_LED_MANUAL      0x04U
#define APP_LED_MAX_TEMP    0x08U
#define APP_LED_OVER_TEMP   0x10U
#define APP_LED_TRIP        0x20U
#define APP_LED_FAN         0x80U

/* 初始化 TM1668 与按键扫描任务 */
void app_display_key_init(void);

/* 显存操作：清空 / 写单个字节（pos 0..13）/ 刷新到屏 */
void app_display_key_clear(void);
void app_display_key_put(uint8_t pos, uint8_t seg);
void app_display_key_flush(void);

/* 取一次按键事件（取走后清空）；无事件返回 APP_KEY_NONE */
app_key_e app_display_key_get(void);

/* 当前是否按住 / 已按住毫秒数 */
bool app_display_key_is_down(app_key_e key);
uint32_t app_display_key_hold_ms(app_key_e key);

#ifdef __cplusplus
}
#endif

#endif /* APP_DISPLAY_KEY_H */
