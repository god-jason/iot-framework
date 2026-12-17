#ifndef APP_RELAY_H
#define APP_RELAY_H

/*
 * app_relay.h - 5 路继电器输出（纯硬件层，不含业务判断）
 *
 *   PC7  风扇
 *   PC6  故障跳闸
 *   PB15 高温跳闸
 *   PB14 超温报警
 *   PB13 开门跳闸
 *
 * 有效电平由 RELAY_ON_LEVEL 宏决定，默认高电平吸合。
 */

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_RELAY_FAN = 0,      /* PC7  风扇 */
    APP_RELAY_FAULT_TRIP,   /* PC6  故障跳闸 */
    APP_RELAY_OVER_TRIP,    /* PB15 高温跳闸 */
    APP_RELAY_OVER_ALARM,   /* PB14 超温报警 */
    APP_RELAY_DOOR_TRIP,    /* PB13 开门跳闸 */
    APP_RELAY_COUNT
} app_relay_e;

/* 初始化 5 路继电器为推挽输出，初始全部断开 */
void app_relay_init(void);

/* 单路开/关（重复设置同一电平不会重复写寄存器） */
void app_relay_set(app_relay_e relay, bool on);

/* 读取当前输出状态 */
bool app_relay_get(app_relay_e relay);

/* 全部断开 */
void app_relay_all_off(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_RELAY_H */
