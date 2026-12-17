#ifndef APP_CFG_H
#define APP_CFG_H

/*
 * app_cfg.h - 温控器配置与工作状态（STRUCT_DEFINE 宏声明，映射到 Modbus）
 *
 * 配置（app_cfg_t）：保持寄存器 0x0000 起，每个字段 1 个寄存器；
 *                   由 config 框架（KV）持久化，可按 JSON 用 cfg 命令读写。
 * 状态（app_state_t）：输入寄存器 0x0000 起，只读，字段顺序即寄存器顺序。
 *
 * 温度统一用 0.1℃（int16），例如 250 表示 25.0℃。
 */

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* KV 键与 Modbus 起始地址 */
#define APP_CFG_KEY         "zhz_cfg"
#define APP_CFG_ADDR        0x0000U
#define APP_STATE_ADDR      0x0000U

/* ============================== 配置字段 ============================== */

#define APP_CFG_FIELDS(X) \
    X(int16,  fan_start_t,    600)   /* 0x00 风扇启动温度 0.1℃ */ \
    X(int16,  fan_stop_t,     500)   /* 0x01 风扇停止温度 0.1℃ */ \
    X(int16,  alarm_t,        800)   /* 0x02 过温报警 0.1℃ */ \
    X(int16,  trip_t,         900)   /* 0x03 过温跳闸 0.1℃ */ \
    X(int16,  cal_a,            0)   /* 0x04 A 相校准 0.1℃ */ \
    X(int16,  cal_b,            0)   /* 0x05 B 相校准 0.1℃ */ \
    X(int16,  cal_c,            0)   /* 0x06 C 相校准 0.1℃ */ \
    X(int16,  cal_h,            0)   /* 0x07 环境校准 0.1℃ */ \
    X(uint16, fan_cycle_min,    0)   /* 0x08 风扇循环停/开分钟数，0=不循环 */ \
    X(uint16, manual_fan,       0)   /* 0x09 0 自动 / 1 常开 / 2 常停 */ \
    X(uint16, door_enable,      1)   /* 0x0A 开门跳闸使能 */ \
    X(uint16, slave_addr,       1)   /* 0x0B Modbus 从站地址 */

STRUCT_DEFINE(app_cfg_t, APP_CFG_FIELDS)

/* ============================== 状态字段 ============================== */

#define APP_STATE_FIELDS(X) \
    X(int16,  temp_a,      0)   /* 0x00 A 相温度 0.1℃ */ \
    X(int16,  temp_b,      0)   /* 0x01 B 相温度 0.1℃ */ \
    X(int16,  temp_c,      0)   /* 0x02 C 相温度 0.1℃ */ \
    X(int16,  temp_h,      0)   /* 0x03 环境温度 0.1℃ */ \
    X(int16,  max_t,       0)   /* 0x04 三相最高温度 0.1℃ */ \
    X(uint16, flag,        0)   /* 0x05 状态位，见 APP_ST_* */ \
    X(uint16, key,         0)   /* 0x06 最近按键码 */ \
    X(uint16, menu,        0)   /* 0x07 当前菜单项，0=正常显示 */ \
    X(uint16, ntc_err,     0)   /* 0x08 NTC 故障位图（bit0..3 = A/B/C/H） */ \
    X(uint16, fan_run,     0)   /* 0x09 风扇当前输出 0/1 */

STRUCT_DEFINE(app_state_t, APP_STATE_FIELDS)

/* 状态位（app_state_t.flag） */
#define APP_ST_FAN          (1U << 0)   /* 风扇运行 */
#define APP_ST_ALARM        (1U << 1)   /* 过温报警 */
#define APP_ST_TRIP         (1U << 2)   /* 过温/开门跳闸 */
#define APP_ST_DOOR         (1U << 3)   /* 门开 */
#define APP_ST_NTC_ERR      (1U << 4)   /* NTC 异常 */
#define APP_ST_MANUAL_FAN   (1U << 5)   /* 手动风扇生效 */
#define APP_ST_BUZZER       (1U << 6)   /* 蜂鸣器响 */
#define APP_ST_FAULT        (1U << 7)   /* 故障输出 */

/* ============================== 接口 ============================== */

/* 初始化：KV 后端 + 注册配置项 + 载入当前配置（失败用默认值） */
int app_cfg_init(void);

/* 当前配置 / 状态（常驻内存，Modbus 与业务共用同一份） */
app_cfg_t *app_cfg(void);
app_state_t *app_state(void);

/* 保存 / 重新载入配置（KV） */
int app_cfg_save(void);
void app_cfg_reload(void);

/* 参数取值范围校验：返回字段序号（0 基），全部合法返回 -1 */
int app_cfg_check_field(uint32_t index);
/* 字段个数（=占用的保持寄存器数） */
uint32_t app_cfg_field_count(void);

/* Modbus 回调：保持寄存器（配置）读写、输入寄存器（状态）只读 */
int app_cfg_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user);
int app_cfg_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user);
int app_state_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user);
uint32_t app_state_reg_count(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CFG_H */
