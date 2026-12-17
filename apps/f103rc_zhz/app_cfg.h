#ifndef APP_CFG_H
#define APP_CFG_H

/*
 * app_cfg.h - 温控器配置与工作状态（STRUCT_DEFINE 宏声明，映射到 Modbus）
 *
 * 配置（app_cfg_t）：保持寄存器 0x0000 起，每个字段 1 个寄存器，
 *                   由 config 框架（KV）持久化，可用 cfg 命令按 JSON 读写。
 * 状态（app_state_t）：输入寄存器 0x0000 起，只读。
 * 手动控制（保持寄存器 0x0100）：写 1 生效的控制位（风扇/跳闸/消音）。
 *
 * 温度统一用 0.1℃（int16），例如 250 表示 25.0℃。
 */

#include "struct.h"

#ifdef __cplusplus
extern "C" {
#endif

/* KV 键与 Modbus 地址 */
#define APP_CFG_KEY         "zhz_cfg"
#define APP_CFG_ADDR        0x0000U
#define APP_STATE_ADDR      0x0000U
#define APP_CTRL_ADDR       0x0100U

/* ============================== 配置字段 ============================== */

#define APP_CFG_FIELDS(X) \
    X(int16,  fan_start_t,    600)   /* 0x00 C2 风扇启动温度 0.1℃ */ \
    X(int16,  fan_stop_t,     500)   /* 0x01 C1 风扇停止温度 0.1℃ */ \
    X(int16,  alarm_t,        800)   /* 0x02 C3 超温报警 */ \
    X(int16,  trip_t,         900)   /* 0x03 C4 高温跳闸 */ \
    X(int16,  cal_a,            0)   /* 0x04 A 相校准 */ \
    X(int16,  cal_b,            0)   /* 0x05 B 相校准 */ \
    X(int16,  cal_c,            0)   /* 0x06 C 相校准 */ \
    X(int16,  cal_h,            0)   /* 0x07 环境校准 */ \
    X(uint16, fan_off_min,      0)   /* 0x08 Fd 风扇停机分钟（0=不循环） */ \
    X(uint16, manual_fan,       0)   /* 0x09 0 自动 / 1 常开 / 2 常停 */ \
    X(uint16, door_enable,      1)   /* 0x0A 开门跳闸使能 */ \
    X(uint16, slave_addr,       1)   /* 0x0B dr Modbus 从站地址 */ \
    X(uint16, parity,           0)   /* 0x0C Pc 0 无 / 1 偶 / 2 奇 */ \
    X(uint16, baud_idx,         5)   /* 0x0D bd 波特率档（5=115200） */ \
    X(int16,  mem_a,            0)   /* 0x0E 断电前 A 相温度 */ \
    X(int16,  mem_b,            0)   /* 0x0F 断电前 B 相温度 */ \
    X(int16,  mem_c,            0)   /* 0x10 断电前 C 相温度 */ \
    X(int16,  mem_h,            0)   /* 0x11 断电前环境温度 */ \
    X(int16,  max_temp,         0)   /* 0x12 历史最高温度 */ \
    X(int16,  sim_temp,         0)   /* 0x13 模拟温度 */ \
    X(uint16, sim_enable,       0)   /* 0x14 模拟温度使能 */

STRUCT_DEFINE(app_cfg_t, APP_CFG_FIELDS)

/* ============================== 状态字段 ============================== */

#define APP_STATE_FIELDS(X) \
    X(int16,  temp_a,      0)   /* 0x00 A 相温度 0.1℃ */ \
    X(int16,  temp_b,      0)   /* 0x01 B 相温度 */ \
    X(int16,  temp_c,      0)   /* 0x02 C 相温度 */ \
    X(int16,  temp_h,      0)   /* 0x03 环境温度 */ \
    X(int16,  max_t,       0)   /* 0x04 三相最高温度 */ \
    X(uint16, flag,        0)   /* 0x05 状态位，见 APP_ST_* */ \
    X(uint16, key,         0)   /* 0x06 最近按键码 */ \
    X(uint16, menu,        0)   /* 0x07 当前菜单/页面编号 */ \
    X(uint16, ntc_err,     0)   /* 0x08 NTC 故障位图（bit0..3 = A/B/C/H） */ \
    X(uint16, fan_run,     0)   /* 0x09 风扇输出 0/1 */ \
    X(uint16, fan_on_min,  0)   /* 0x0A 风扇累计运行分钟 */ \
    X(uint16, fan_off_min, 0)   /* 0x0B 风扇累计停机分钟 */ \
    X(uint16, ctrl,        0)   /* 0x0C 手动控制位（同 0x0100） */

STRUCT_DEFINE(app_state_t, APP_STATE_FIELDS)

/* 状态位（app_state_t.flag） */
#define APP_ST_FAN          (1U << 0)   /* 风扇运行 */
#define APP_ST_ALARM        (1U << 1)   /* 超温报警 */
#define APP_ST_TRIP         (1U << 2)   /* 高温/开门跳闸 */
#define APP_ST_DOOR         (1U << 3)   /* 门开 */
#define APP_ST_NTC_ERR      (1U << 4)   /* NTC 异常 */
#define APP_ST_MANUAL_FAN   (1U << 5)   /* 手动风扇生效 */
#define APP_ST_BUZZER       (1U << 6)   /* 蜂鸣器鸣叫 */
#define APP_ST_FAULT        (1U << 7)   /* 故障跳闸输出 */
#define APP_ST_MUTE         (1U << 8)   /* 手动消音中 */

/* 手动控制位（0x0100 与 app_state_t.ctrl） */
#define APP_CTRL_MANUAL_FAN_ON  (1U << 0)   /* 强制风扇常开 */
#define APP_CTRL_REMOTE_TRIP    (1U << 1)   /* 远程跳闸 */
#define APP_CTRL_BUZZER_MUTE    (1U << 2)   /* 手动消音 */

/* ============================== 接口 ============================== */

/* 初始化：KV 后端 + 注册配置项 + 载入当前配置（失败用默认值） */
int app_cfg_init(void);

app_cfg_t *app_cfg(void);
app_state_t *app_state(void);

/* 保存 / 重新载入配置（KV） */
int app_cfg_save(void);
void app_cfg_reload(void);

/* 参数校验：返回越界字段序号（0 基），全部合法返回 -1 */
int app_cfg_check_field(uint32_t index);
/* 阈值顺序校验：C1<=C2<=C3<=C4，返回 -1 合法 */
int app_cfg_check_order(void);
/* 配置字段数（= 保持寄存器数量） */
uint32_t app_cfg_field_count(void);

/* Modbus 回调：配置（保持）、状态（输入）、手动控制（保持 0x0100） */
int app_cfg_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user);
int app_cfg_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user);
int app_state_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user);
uint32_t app_state_reg_count(void);
int app_ctrl_read_regs(uint16_t addr, uint16_t *values, uint16_t qty, void *user);
int app_ctrl_write_regs(uint16_t addr, const uint16_t *values, uint16_t qty, void *user);

/* 手动控制位查询 */
uint16_t app_ctrl_bits(void);
bool app_ctrl_manual_fan_on(void);
bool app_ctrl_remote_trip(void);
bool app_ctrl_buzzer_mute(void);
void app_ctrl_clear_mute(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CFG_H */
