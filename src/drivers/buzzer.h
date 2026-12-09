#ifndef BUZZER_H
#define BUZZER_H

/*
 * 蜂鸣器驱动（GPIO 电平触发）。
 *
 * pin 用平台逻辑引脚编码 HAL_PIN(port, index)：
 *   0 = PA / 1 = PB / 2 = PC / 3 = PD（见 hal_gpio.h）。
 */

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint16_t pin;           /* HAL_PIN(port, index) */
    uint8_t  active_level;  /* 1 = 高电平鸣叫，0 = 低电平鸣叫 */
} buzzer_t;

/* 初始化：配置为推挽输出并置为"不鸣叫"电平 */
int buzzer_init(buzzer_t *buzzer, uint16_t pin, uint8_t active_level);

int buzzer_beep(buzzer_t *buzzer, uint32_t ms);   /* 鸣叫一段时间(阻塞) */
int buzzer_start(buzzer_t *buzzer);               /* 开始持续鸣叫 */
int buzzer_stop(buzzer_t *buzzer);

#ifdef __cplusplus
}
#endif

#endif /* BUZZER_H */
