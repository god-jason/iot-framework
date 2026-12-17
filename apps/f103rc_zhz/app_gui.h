#ifndef APP_GUI_H
#define APP_GUI_H

/*
 * app_gui.h - 显示组织、按键菜单与温控逻辑
 *
 * 100ms 任务内完成：
 *   1. 取 NTC 温度 -> 更新工作状态（app_state_t）；
 *   2. 温控逻辑：风扇启停（含手动/循环停）、过温报警、过温跳闸、开门跳闸、
 *      NTC 故障；
 *   3. 显示：正常循环显示 A/B/C/H 温度；菜单显示参数；测试模式自检输出；
 *   4. 按键：SET 进菜单/下一项/保存；ADD/DEC 调整；FAN 退出；
 *      长按 SET 进测试模式，长按 FAN 切换手动风扇。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 创建显示/控制任务（依赖 app_cfg / app_sensor / app_device / app_display_key） */
void app_gui_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_GUI_H */
