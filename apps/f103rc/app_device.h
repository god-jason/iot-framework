#ifndef APP_DEVICE_H
#define APP_DEVICE_H

/*
 * app_device.h - STM32F103CBT6 应用级设备初始化
 *
 * 板载 LED、继电器/输入测试、PWM/风扇/步进注册与心跳任务。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 继电器（PC7/PC6/PB15/PB14/PB13）依次开关 + PA15 输入电平打印 */
void app_device_io_test_init(void);

/* 四路 NTC 3950 100K 测温（PA4/PA5/PA6/PA7），每秒打印一次温度 */
void app_device_ntc_test_init(void);

/* TM1668 数码管 + 按键板（CS/CLK/DAT = PB5/PB6/PB7）显示与按键测试 */
void app_device_display_key_test_init(void);

/* 初始化 LED，注册 gpio 命令与风扇/步进，并创建 1Hz 心跳任务 */
void app_device_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_DEVICE_H */
