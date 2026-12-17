#ifndef APP_SENSOR_H
#define APP_SENSOR_H

/*
 * app_sensor.h - 四路 NTC 测温（A/B/C 相 + H 环境）
 *
 * 分压拓扑：3.3V -- NTC --+-- 100k -- GND，ADC 取中点（PA4/PA5/PA6/PA7）。
 *   Vnode = 3.3 * R_pull / (R_ntc + R_pull)  =>  R_ntc = R_pull * (1 - v) / v
 *   T(K)  = 1 / (1/T0 + ln(R_ntc/R0) / B)
 * 温度单位 0.1℃，便于直接和 Modbus 寄存器/配置比较。
 */

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    APP_NTC_A = 0,      /* PA4：A 相 */
    APP_NTC_B,          /* PA5：B 相 */
    APP_NTC_C,          /* PA6：C 相 */
    APP_NTC_H,          /* PA7：环境 */
    APP_NTC_COUNT
} app_ntc_e;

/* 初始化 ADC 与引脚，并创建采样任务（100ms 周期） */
void app_sensor_init(void);

/* 读取最近一次滤波后的温度（0.1℃）与故障码（0 正常 / 1 开路 / 2 短路） */
void app_sensor_get(int16_t temp[APP_NTC_COUNT], uint8_t err[APP_NTC_COUNT]);

/* 是否存在任一通道故障 */
bool app_sensor_has_error(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_SENSOR_H */
