/*
 * app_gui.c - 温控逻辑、参数菜单、显示与测试页
 *
 * 菜单结构（移植自 lhz-stm8）：
 *   P00 显示页（SET 退出）
 *   P01 断电记忆查看（H/A/b/C，ADD 切换）
 *   P02 风机周期 Fd（停机分钟）
 *   P03 报警阈值 C1~C4（C1 风扇停、C2 风扇启、C3 超温报警、C4 高温跳闸）
 *   P04 温度校准 A/b/C/H
 *   P05 模拟温度（使能后用模拟值参与控制与保护）
 *   P06 保留
 *   P07 通讯参数 dr（地址）/ Pc（校验）/ bd（波特率）
 * 任意菜单页 30 秒无按键自动保存退出；阈值调整带顺序约束。
 *
 * 显示布局（TM1668 14 字节显存）：
 *   ram[0] 指示灯、ram[2] 相位/标识字符、ram[4] 个位(带小数点)、
 *   ram[6] 十位、ram[8] 百位、ram[10] 横线
 */

#include "app_gui.h"

#include "app_cfg.h"
#include "app_device.h"
#include "app_display_key.h"
#include "app_relay.h"
#include "app_sensor.h"
#include "app_uart.h"

#include "common.h"
#include "log.h"
#include "ros.h"

/* 任务与超时 */
#define GUI_PERIOD_MS       100U
#define GUI_STACK_SIZE      1024U
#define GUI_CYCLE_MS        2000U       /* 正常页 A/b/C/H 轮换 */
#define GUI_MENU_IDLE_MS    30000U      /* 菜单无按键超时 */
#define GUI_TEST_IDLE_MS    30000U      /* 测试页无按键超时 */
#define GUI_HYST            5           /* 阈值回差 0.5℃ */
#define GUI_COMBO_MS        6000U       /* SET+DEC 长按进测试页 */
#define GUI_SILENCE_MS      2000U       /* 长按 DEC 消音 */
#define GUI_TEST_STEP_MS    500U        /* 测试页显示刷新 */

/* 断电记忆 / 最高温记录 */
#define GUI_RECORD_MS       1000U
#define GUI_RECORD_DIFF     2           /* 0.2℃ 变化即记录 */
#define GUI_SAVE_MS         60000U      /* 至少 60s 落盘一次 */

/* 七段码补充字符 */
#define SEG_P               0xBCU
#define SEG_A               0xBDU
#define SEG_b               0xCDU
#define SEG_C               0xD8U
#define SEG_H               0xADU
#define SEG_d               0xE5U
#define SEG_F               0x9CU
#define SEG_E               0xDCU
#define SEG_r               0x84U
#define SEG_t               0xCCU
#define SEG_S               0x5DU
#define SEG_BLANK           0x00U
#define SEG_DASH            0x04U
#define SEG_DP              0x02U

/* 页面/菜单编号（也写到状态寄存器 menu 字段） */
#define GUI_MENU_BASE       100U
#define GUI_MEM_BASE        200U
#define GUI_FAN_PAGE        300U
#define GUI_ALARM_BASE      310U
#define GUI_CAL_BASE        320U
#define GUI_SIM_PAGE        330U
#define GUI_COMM_BASE       340U
#define GUI_TEST_PAGE       400U

typedef enum {
    GUI_ST_NORMAL = 0,
    GUI_ST_MENU,
    GUI_ST_MEM,
    GUI_ST_FAN_SET,
    GUI_ST_ALARM_EDIT,
    GUI_ST_CAL_EDIT,
    GUI_ST_SIM_EDIT,
    GUI_ST_COMM_EDIT,
    GUI_ST_TEST
} gui_state_e;

static ros_task_t s_task;
static uint8_t    s_stack[GUI_STACK_SIZE];

static gui_state_e s_gui;
static uint8_t  s_menu;         /* 0..7 = P00..P07 */
static uint8_t  s_sub;          /* 子项：C1..C4 / A..H / dr,pc,bd / 记忆项 */
static uint32_t s_idle_ms;

static uint8_t  s_disp_phase;
static uint32_t s_disp_ms;
static bool     s_max_disp;     /* 正常页显示历史最高温 */
static uint32_t s_test_ms;

/* 报警/消音 */
static bool     s_mute;
static bool     s_alarm_prev;

/* 风扇 */
static bool     s_fan_req;
static uint32_t s_fan_cycle_ms;
static uint32_t s_min_ms;

/* 记忆与落盘 */
static uint32_t s_record_ms;
static uint32_t s_save_ms;
static bool     s_dirty;

/* ============================== 显示工具 ============================== */

static void gui_show_tenths(uint16_t tenths)
{
    app_display_key_put(4U, app_seg_digits[tenths % 10U]);
    app_display_key_put(6U, (uint8_t)(app_seg_digits[(tenths / 10U) % 10U] | SEG_DP));
    app_display_key_put(8U, ((tenths / 100U) != 0U)
                             ? app_seg_digits[(tenths / 100U) % 10U] : SEG_BLANK);
}

static void gui_show_int(uint16_t value)
{
    uint8_t ones = (uint8_t)(value % 10U);
    uint8_t tens = (uint8_t)((value / 10U) % 10U);
    uint8_t hund = (uint8_t)((value / 100U) % 10U);

    app_display_key_put(4U, app_seg_digits[ones]);
    app_display_key_put(6U, ((tens != 0U) || (hund != 0U)) ? app_seg_digits[tens] : SEG_BLANK);
    app_display_key_put(8U, (hund != 0U) ? app_seg_digits[hund] : SEG_BLANK);
}

/* 温度：<100℃ 用 xx.x，否则取整 xxx；负数百位显示负号 */
static void gui_show_temp(int16_t temp)
{
    uint16_t v;

    if (temp < 0) {
        v = (uint16_t)(-temp);
        app_display_key_put(8U, SEG_DASH);
        if (v >= 1000U) {
            app_display_key_put(6U, app_seg_digits[(v / 10U) % 10U]);
            app_display_key_put(4U, app_seg_digits[(v / 100U) % 10U]);
        } else {
            app_display_key_put(6U, (uint8_t)(app_seg_digits[(v / 10U) % 10U] | SEG_DP));
            app_display_key_put(4U, app_seg_digits[v % 10U]);
        }
        return;
    }
    if (temp >= 1000) {
        gui_show_int((uint16_t)temp / 10U);
    } else {
        gui_show_tenths((uint16_t)temp);
    }
}

static void gui_show_leds(const app_state_t *st)
{
    uint8_t led = 0U;

    if ((st->flag & APP_ST_FAULT) != 0U) {
        led |= APP_LED_FAULT;
    }
    if ((st->flag & APP_ST_MANUAL_FAN) != 0U) {
        led |= APP_LED_MANUAL;
    }
    if ((st->flag & APP_ST_ALARM) != 0U) {
        led |= APP_LED_OVER_TEMP;
    }
    if ((st->flag & APP_ST_TRIP) != 0U) {
        led |= APP_LED_TRIP;
    }
    if ((st->flag & APP_ST_FAN) != 0U) {
        led |= APP_LED_FAN;
    }
    if (s_max_disp) {
        led |= APP_LED_MAX_TEMP;
    }
    app_display_key_put(0U, led);
    app_display_key_put(10U, SEG_DASH);
}

/* ============================== 状态同步 ============================== */

static void gui_set_page(uint16_t page)
{
    app_state()->menu = page;
}

static void gui_enter(gui_state_e st, uint8_t sub)
{
    s_gui = st;
    s_sub = sub;
    s_idle_ms = 0U;
}

/* ============================== 控制逻辑 ============================== */

static int16_t gui_max_phase(const int16_t *t)
{
    int16_t m = t[APP_NTC_A];

    if (t[APP_NTC_B] > m) {
        m = t[APP_NTC_B];
    }
    if (t[APP_NTC_C] > m) {
        m = t[APP_NTC_C];
    }
    return m;
}

/* 风扇周期：自动模式下运行 1 分钟、停机 Fd 分钟循环 */
static bool gui_fan_cycle_allow(uint16_t off_min)
{
    uint32_t on_ms = 60000UL;
    uint32_t off_ms = (uint32_t)off_min * 60000UL;

    s_fan_cycle_ms += GUI_PERIOD_MS;
    if (s_fan_cycle_ms >= (on_ms + off_ms)) {
        s_fan_cycle_ms = 0U;
    }
    return (s_fan_cycle_ms < on_ms);
}

static void gui_control(void)
{
    app_cfg_t *cfg = app_cfg();
    app_state_t *st = app_state();
    int16_t t[APP_NTC_COUNT] = { 0 };
    uint8_t err[APP_NTC_COUNT] = { 0 };
    uint8_t ntc_err = 0U;
    uint8_t i;
    bool alarm = false;
    bool trip = false;
    bool door;
    bool sim = (cfg->sim_enable != 0U);

    app_sensor_get(t, err);
    for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
        if (err[i] != 0U) {
            ntc_err |= (uint8_t)(1U << i);
        }
    }

    if (sim) {
        /* 模拟温度：四相统一用模拟值，屏蔽探头故障判定 */
        for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
            t[i] = cfg->sim_temp;
        }
        ntc_err = 0U;
    }

    st->temp_a = t[APP_NTC_A];
    st->temp_b = t[APP_NTC_B];
    st->temp_c = t[APP_NTC_C];
    st->temp_h = t[APP_NTC_H];
    st->max_t = gui_max_phase(t);
    st->ntc_err = ntc_err;

    /* ---------- 门开关 ---------- */
    door = app_device_door_open();
    if (door) {
        st->flag |= APP_ST_DOOR;
    } else {
        st->flag &= (uint16_t)~APP_ST_DOOR;
    }
    app_relay_set(APP_RELAY_DOOR_TRIP, door);

    /* ---------- 风扇 ---------- */
    if (cfg->manual_fan == 1U) {
        s_fan_req = true;
        st->flag |= APP_ST_MANUAL_FAN;
    } else if (cfg->manual_fan == 2U) {
        s_fan_req = false;
        st->flag |= APP_ST_MANUAL_FAN;
    } else {
        bool need = s_fan_req;

        st->flag &= (uint16_t)~APP_ST_MANUAL_FAN;
        if (st->max_t >= cfg->fan_start_t) {
            need = true;
        }
        if (st->max_t <= cfg->fan_stop_t) {
            need = false;
        }
        if ((cfg->fan_off_min > 0U) && need) {
            need = gui_fan_cycle_allow(cfg->fan_off_min);
        } else {
            s_fan_cycle_ms = 0U;
        }
        s_fan_req = need;
    }
    /* Modbus 强制开风扇优先 */
    if (app_ctrl_manual_fan_on()) {
        s_fan_req = true;
        st->flag |= APP_ST_MANUAL_FAN;
    }
    app_relay_set(APP_RELAY_FAN, s_fan_req);
    st->fan_run = s_fan_req ? 1U : 0U;
    if (s_fan_req) {
        st->flag |= APP_ST_FAN;
    } else {
        st->flag &= (uint16_t)~APP_ST_FAN;
    }

    /* ---------- 过温报警 / 跳闸 ---------- */
    if (ntc_err == 0U) {
        if (st->max_t >= (int16_t)(cfg->alarm_t + GUI_HYST)) {
            alarm = true;
        } else if (st->max_t <= (int16_t)(cfg->alarm_t - GUI_HYST)) {
            alarm = false;
        } else {
            alarm = (st->flag & APP_ST_ALARM) != 0U;
        }

        if (st->max_t >= (int16_t)(cfg->trip_t + GUI_HYST)) {
            trip = true;
        } else if (st->max_t <= (int16_t)(cfg->trip_t - GUI_HYST)) {
            trip = false;
        } else {
            trip = (st->flag & APP_ST_TRIP) != 0U;
        }
    }

    /* 开门跳闸 / Modbus 远程跳闸 */
    if ((cfg->door_enable != 0U) && door) {
        trip = true;
    }
    if (app_ctrl_remote_trip()) {
        trip = true;
    }

    if (alarm) {
        st->flag |= APP_ST_ALARM;
    } else {
        st->flag &= (uint16_t)~APP_ST_ALARM;
    }
    app_relay_set(APP_RELAY_OVER_ALARM, alarm);

    if (trip) {
        st->flag |= APP_ST_TRIP;
    } else {
        st->flag &= (uint16_t)~APP_ST_TRIP;
    }
    app_relay_set(APP_RELAY_OVER_TRIP, trip);

    /* ---------- 故障：NTC 异常 ---------- */
    {
        bool fault = (ntc_err != 0U);

        if (fault) {
            st->flag |= APP_ST_FAULT;
        } else {
            st->flag &= (uint16_t)~APP_ST_FAULT;
        }
        app_relay_set(APP_RELAY_FAULT_TRIP, fault | trip);
    }

    /* ---------- 蜂鸣器与手动消音 ---------- */
    {
        bool loud = alarm || trip || (ntc_err != 0U);

        /* 新的报警沿自动解除消音；报警全部消失也解除 */
        if (loud && !s_alarm_prev) {
            s_mute = false;
            app_ctrl_clear_mute();
        }
        if (!loud) {
            s_mute = false;
            app_ctrl_clear_mute();
        }
        if (app_ctrl_buzzer_mute()) {
            s_mute = true;
        }
        s_alarm_prev = loud;

        if (s_mute) {
            st->flag |= APP_ST_MUTE;
        } else {
            st->flag &= (uint16_t)~APP_ST_MUTE;
        }
        if (loud && !s_mute) {
            st->flag |= APP_ST_BUZZER;
        } else {
            st->flag &= (uint16_t)~APP_ST_BUZZER;
        }
        app_device_set_alarm(loud && !s_mute);
    }
}

/* 每秒：断电记忆 + 历史最高温 */
static void gui_record(void)
{
    app_cfg_t *cfg = app_cfg();
    app_state_t *st = app_state();
    bool changed = false;

    s_record_ms += GUI_PERIOD_MS;
    if (s_record_ms < GUI_RECORD_MS) {
        return;
    }
    s_record_ms = 0U;

    if ((st->ntc_err & 0x01U) == 0U &&
        ((st->temp_a - cfg->mem_a) >= GUI_RECORD_DIFF ||
         (cfg->mem_a - st->temp_a) >= GUI_RECORD_DIFF)) {
        cfg->mem_a = st->temp_a;
        changed = true;
    }
    if ((st->ntc_err & 0x02U) == 0U &&
        ((st->temp_b - cfg->mem_b) >= GUI_RECORD_DIFF ||
         (cfg->mem_b - st->temp_b) >= GUI_RECORD_DIFF)) {
        cfg->mem_b = st->temp_b;
        changed = true;
    }
    if ((st->ntc_err & 0x04U) == 0U &&
        ((st->temp_c - cfg->mem_c) >= GUI_RECORD_DIFF ||
         (cfg->mem_c - st->temp_c) >= GUI_RECORD_DIFF)) {
        cfg->mem_c = st->temp_c;
        changed = true;
    }
    if ((st->ntc_err & 0x08U) == 0U &&
        ((st->temp_h - cfg->mem_h) >= GUI_RECORD_DIFF ||
         (cfg->mem_h - st->temp_h) >= GUI_RECORD_DIFF)) {
        cfg->mem_h = st->temp_h;
        changed = true;
    }
    if (st->max_t > cfg->max_temp) {
        cfg->max_temp = st->max_t;
        changed = true;
    }
    if (changed) {
        s_dirty = true;
    }

    /* 风扇累计计时（分钟级） */
    s_min_ms += GUI_RECORD_MS;
    if (s_min_ms >= 60000U) {
        s_min_ms = 0U;
        if (s_fan_req) {
            if (st->fan_on_min < 65535U) {
                st->fan_on_min++;
            }
        } else if (st->fan_off_min < 65535U) {
            st->fan_off_min++;
        }
    }

    /* 限制落盘频率 */
    s_save_ms += GUI_RECORD_MS;
    if (s_dirty && (s_save_ms >= GUI_SAVE_MS)) {
        s_save_ms = 0U;
        s_dirty = false;
        (void)app_cfg_save();
    }
}

/* ============================== 菜单 ============================== */

static const char *const s_menu_name[8] = {
    "P00 display", "P01 memory", "P02 fan cycle", "P03 alarm",
    "P04 calib", "P05 sim", "P06 reserved", "P07 comm"
};

static const uint8_t s_cal_char[4] = { SEG_A, SEG_b, SEG_C, SEG_H };
static const uint8_t s_comm_char[3] = { SEG_d, SEG_P, SEG_b };

/* 取第 index 个配置字段（0 基），用于菜单读写 */
static uint16_t gui_cfg_get(uint32_t index)
{
    const uint16_t *w = (const uint16_t *)app_cfg();

    return (index < app_cfg_field_count()) ? w[index] : 0U;
}

static void gui_cfg_set(uint32_t index, int32_t value)
{
    uint16_t *w = (uint16_t *)app_cfg();

    if (value < 0) {
        value = 0;
    }
    if (value > 65535) {
        value = 65535;
    }
    if (index < app_cfg_field_count()) {
        w[index] = (uint16_t)value;
    }
}

/* 配置字段下标 */
#define IDX_FAN_START   0U
#define IDX_FAN_STOP    1U
#define IDX_ALARM       2U
#define IDX_TRIP        3U
#define IDX_CAL_A       4U
#define IDX_FAN_OFF     8U
#define IDX_SLAVE       11U
#define IDX_PARITY      12U
#define IDX_BAUD        13U
#define IDX_MEM_A       14U
#define IDX_MEM_B       15U
#define IDX_MEM_C       16U
#define IDX_MEM_H       17U
#define IDX_MAX_TEMP    18U
#define IDX_SIM_TEMP    19U
#define IDX_SIM_EN      20U

/* 报警阈值项：C1..C4 对应的字段与最小值约束 */
static const uint8_t s_alarm_idx[4] = { IDX_FAN_STOP, IDX_FAN_START, IDX_ALARM, IDX_TRIP };

/* 步进 0.5℃（5 个 0.1 单位），带顺序约束 */
static void gui_alarm_adjust(int8_t dir)
{
    int32_t v = (int32_t)(int16_t)gui_cfg_get(s_alarm_idx[s_sub]);
    int32_t lo = (s_sub == 0U) ? -400
                 : (int32_t)(int16_t)gui_cfg_get(s_alarm_idx[s_sub - 1U]);
    int32_t hi = (s_sub == 3U) ? 2000
                 : (int32_t)(int16_t)gui_cfg_get(s_alarm_idx[s_sub + 1U]);

    v += (int32_t)dir * 5;
    if (v < lo) {
        v = lo;
    }
    if (v > hi) {
        v = hi;
    }
    if (v < -400) {
        v = -400;
    }
    if (v > 2000) {
        v = 2000;
    }
    gui_cfg_set(s_alarm_idx[s_sub], v);
}

static void gui_menu_draw(void)
{
    app_display_key_clear();
    gui_show_leds(app_state());
    app_display_key_put(2U, SEG_P);
    gui_show_int(s_menu);
    app_display_key_flush();
}

static void gui_mem_draw(void)
{
    static const uint8_t chars[4] = { SEG_H, SEG_A, SEG_b, SEG_C };
    static const uint8_t idxs[4] = { IDX_MEM_H, IDX_MEM_A, IDX_MEM_B, IDX_MEM_C };

    app_display_key_clear();
    gui_show_leds(app_state());
    app_display_key_put(2U, chars[s_sub]);
    gui_show_temp((int16_t)gui_cfg_get(idxs[s_sub]));
    app_display_key_flush();
}

static void gui_edit_draw(uint8_t head, int32_t value, bool tenths)
{
    app_display_key_clear();
    gui_show_leds(app_state());
    app_display_key_put(2U, head);
    if (tenths) {
        gui_show_temp((int16_t)value);
    } else {
        gui_show_int((uint16_t)((value < 0) ? 0 : value));
    }
    app_display_key_flush();
}

/* 菜单页显示 */
static void gui_menu_page_draw(void)
{
    switch (s_gui) {
    case GUI_ST_MENU:
        gui_menu_draw();
        break;
    case GUI_ST_MEM:
        gui_mem_draw();
        break;
    case GUI_ST_FAN_SET:
        gui_edit_draw(SEG_F, (int32_t)gui_cfg_get(IDX_FAN_OFF), false);
        break;
    case GUI_ST_ALARM_EDIT:
        gui_edit_draw((uint8_t)app_seg_digits[s_sub + 1U],
                      (int32_t)(int16_t)gui_cfg_get(s_alarm_idx[s_sub]), true);
        break;
    case GUI_ST_CAL_EDIT:
        gui_edit_draw(s_cal_char[s_sub],
                      (int32_t)(int16_t)gui_cfg_get((uint32_t)IDX_CAL_A + s_sub), true);
        break;
    case GUI_ST_SIM_EDIT:
        gui_edit_draw(SEG_S, (int32_t)(int16_t)gui_cfg_get(IDX_SIM_TEMP), true);
        break;
    case GUI_ST_COMM_EDIT:
        if (s_sub == 0U) {
            gui_edit_draw(s_comm_char[0], (int32_t)gui_cfg_get(IDX_SLAVE), false);
        } else if (s_sub == 1U) {
            gui_edit_draw(s_comm_char[1], (int32_t)gui_cfg_get(IDX_PARITY), false);
        } else {
            gui_edit_draw(s_comm_char[2],
                          (int32_t)app_uart_baud_at((uint8_t)gui_cfg_get(IDX_BAUD)),
                          false);
        }
        break;
    default:
        break;
    }
}

/* 保存并退出菜单 */
static void gui_menu_exit(bool save)
{
    if (save) {
        if (app_cfg_check_order() >= 0) {
            LOG_WARN("gui", "threshold order invalid");
        } else {
            (void)app_cfg_save();
            (void)app_uart_reconfigure(app_uart_baud_at((uint8_t)app_cfg()->baud_idx),
                                       (uint8_t)app_cfg()->parity);
            LOG_INFO("gui", "menu saved");
        }
    }
    gui_enter(GUI_ST_NORMAL, 0U);
    gui_set_page(0U);
}

/* 菜单页按键处理 */
static void gui_menu_key(app_key_e key)
{
    switch (s_gui) {
    case GUI_ST_MENU:
        if (key == APP_KEY_ADD) {
            s_menu = (uint8_t)((s_menu + 1U) % 8U);
            gui_set_page((uint16_t)(GUI_MENU_BASE + s_menu));
        } else if (key == APP_KEY_DEC) {
            s_menu = (uint8_t)((s_menu + 7U) % 8U);
            gui_set_page((uint16_t)(GUI_MENU_BASE + s_menu));
        } else if (key == APP_KEY_SET) {
            switch (s_menu) {
            case 0U:    /* P00：退出 */
                gui_menu_exit(true);
                break;
            case 1U:
                gui_enter(GUI_ST_MEM, 0U);
                gui_set_page(GUI_MEM_BASE);
                break;
            case 2U:
                gui_enter(GUI_ST_FAN_SET, 0U);
                gui_set_page(GUI_FAN_PAGE);
                break;
            case 3U:
                gui_enter(GUI_ST_ALARM_EDIT, 0U);
                gui_set_page(GUI_ALARM_BASE);
                break;
            case 4U:
                gui_enter(GUI_ST_CAL_EDIT, 0U);
                gui_set_page(GUI_CAL_BASE);
                break;
            case 5U:
                gui_enter(GUI_ST_SIM_EDIT, 0U);
                gui_set_page(GUI_SIM_PAGE);
                break;
            case 6U:    /* P06 保留 */
                break;
            default:
                gui_enter(GUI_ST_COMM_EDIT, 0U);
                gui_set_page(GUI_COMM_BASE);
                break;
            }
        }
        break;

    case GUI_ST_MEM:
        if (key == APP_KEY_ADD) {
            s_sub = (uint8_t)((s_sub + 1U) % 4U);
            gui_set_page((uint16_t)(GUI_MEM_BASE + s_sub));
        } else if (key == APP_KEY_SET || key == APP_KEY_DEC) {
            gui_enter(GUI_ST_MENU, 0U);
            gui_set_page((uint16_t)(GUI_MENU_BASE + s_menu));
        }
        break;

    case GUI_ST_FAN_SET:
        if (key == APP_KEY_ADD) {
            gui_cfg_set(IDX_FAN_OFF, (int32_t)gui_cfg_get(IDX_FAN_OFF) + 1);
        } else if (key == APP_KEY_DEC) {
            gui_cfg_set(IDX_FAN_OFF, (int32_t)gui_cfg_get(IDX_FAN_OFF) - 1);
        } else if (key == APP_KEY_SET) {
            gui_menu_exit(true);
        }
        break;

    case GUI_ST_ALARM_EDIT:
        if (key == APP_KEY_ADD) {
            gui_alarm_adjust(+1);
        } else if (key == APP_KEY_DEC) {
            gui_alarm_adjust(-1);
        } else if (key == APP_KEY_SET) {
            if (s_sub < 3U) {
                s_sub++;
                gui_set_page((uint16_t)(GUI_ALARM_BASE + s_sub));
            } else {
                gui_menu_exit(true);
            }
        }
        break;

    case GUI_ST_CAL_EDIT:
        if (key == APP_KEY_ADD) {
            gui_cfg_set((uint32_t)IDX_CAL_A + s_sub,
                        (int32_t)(int16_t)gui_cfg_get((uint32_t)IDX_CAL_A + s_sub) + 1);
        } else if (key == APP_KEY_DEC) {
            gui_cfg_set((uint32_t)IDX_CAL_A + s_sub,
                        (int32_t)(int16_t)gui_cfg_get((uint32_t)IDX_CAL_A + s_sub) - 1);
        } else if (key == APP_KEY_SET) {
            if (s_sub < 3U) {
                s_sub++;
                gui_set_page((uint16_t)(GUI_CAL_BASE + s_sub));
            } else {
                gui_menu_exit(true);
            }
        }
        break;

    case GUI_ST_SIM_EDIT:
        if (key == APP_KEY_ADD) {
            gui_cfg_set(IDX_SIM_TEMP, (int32_t)(int16_t)gui_cfg_get(IDX_SIM_TEMP) + 10);
        } else if (key == APP_KEY_DEC) {
            gui_cfg_set(IDX_SIM_TEMP, (int32_t)(int16_t)gui_cfg_get(IDX_SIM_TEMP) - 10);
        } else if (key == APP_KEY_SET) {
            /* SET 切换模拟使能并保存 */
            gui_cfg_set(IDX_SIM_EN, (gui_cfg_get(IDX_SIM_EN) == 0U) ? 1 : 0);
            LOG_INFO("gui", "sim %s %d.%dC",
                     (gui_cfg_get(IDX_SIM_EN) != 0U) ? "on" : "off",
                     (int)((int16_t)gui_cfg_get(IDX_SIM_TEMP) / 10),
                     (int)((int16_t)gui_cfg_get(IDX_SIM_TEMP) % 10));
            gui_menu_exit(true);
        }
        break;

    case GUI_ST_COMM_EDIT:
        if (key == APP_KEY_ADD || key == APP_KEY_DEC) {
            int32_t d = (key == APP_KEY_ADD) ? 1 : -1;

            if (s_sub == 0U) {
                int32_t v = (int32_t)gui_cfg_get(IDX_SLAVE) + d;

                if (v < 1) {
                    v = 1;
                }
                if (v > 247) {
                    v = 247;
                }
                gui_cfg_set(IDX_SLAVE, v);
            } else if (s_sub == 1U) {
                int32_t v = (int32_t)gui_cfg_get(IDX_PARITY) + d;

                if (v < 0) {
                    v = 0;
                }
                if (v > 2) {
                    v = 2;
                }
                gui_cfg_set(IDX_PARITY, v);
            } else {
                int32_t v = (int32_t)gui_cfg_get(IDX_BAUD) + d;

                if (v < 0) {
                    v = 0;
                }
                if (v >= (int32_t)APP_UART_BAUD_COUNT) {
                    v = (int32_t)APP_UART_BAUD_COUNT - 1;
                }
                gui_cfg_set(IDX_BAUD, v);
            }
        } else if (key == APP_KEY_SET) {
            if (s_sub < 2U) {
                s_sub++;
                gui_set_page((uint16_t)(GUI_COMM_BASE + s_sub));
            } else {
                gui_menu_exit(true);
            }
        }
        break;

    default:
        break;
    }
}

/* ============================== 测试页 ============================== */

static void gui_test_draw(void)
{
    s_test_ms += GUI_PERIOD_MS;

    app_display_key_clear();
    app_display_key_put(2U, SEG_t);
    app_display_key_put(4U, SEG_S);
    app_display_key_put(6U, SEG_t);
    /* 门状态：门开时点亮小数点提示 */
    app_display_key_put(8U, (app_device_door_open()) ? (uint8_t)(SEG_DP) : SEG_BLANK);
    app_display_key_flush();

    /* 门联锁：门开时蜂鸣器 + 开门跳闸继电器 */
    if (app_device_door_open()) {
        app_device_set_alarm(true);
        app_relay_set(APP_RELAY_DOOR_TRIP, true);
    } else {
        app_device_set_alarm(false);
        app_relay_set(APP_RELAY_DOOR_TRIP, false);
    }
}

static void gui_test_key(app_key_e key)
{
    switch (key) {
    case APP_KEY_SET:
        app_relay_set(APP_RELAY_FAN, !app_relay_get(APP_RELAY_FAN));
        break;
    case APP_KEY_ADD:
        app_relay_set(APP_RELAY_OVER_ALARM, !app_relay_get(APP_RELAY_OVER_ALARM));
        break;
    case APP_KEY_DEC:
        app_relay_set(APP_RELAY_OVER_TRIP, !app_relay_get(APP_RELAY_OVER_TRIP));
        break;
    case APP_KEY_FAN:
        app_relay_set(APP_RELAY_FAULT_TRIP, !app_relay_get(APP_RELAY_FAULT_TRIP));
        break;
    default:
        return;
    }
    LOG_INFO("gui", "test relay toggled");
}

/* ============================== 正常页 ============================== */

static void gui_normal_draw(void)
{
    const app_state_t *st = app_state();
    int16_t temp;
    uint8_t ntc_err;

    app_display_key_clear();
    gui_show_leds(st);

    if (s_max_disp) {
        app_display_key_put(2U, SEG_BLANK);
        gui_show_temp(st->max_t);
        app_display_key_flush();
        return;
    }

    switch (s_disp_phase) {
    case 0U:
        app_display_key_put(2U, SEG_A);
        temp = st->temp_a;
        ntc_err = (uint8_t)((st->ntc_err & 0x01U) != 0U);
        break;
    case 1U:
        app_display_key_put(2U, SEG_b);
        temp = st->temp_b;
        ntc_err = (uint8_t)((st->ntc_err & 0x02U) != 0U);
        break;
    case 2U:
        app_display_key_put(2U, SEG_C);
        temp = st->temp_c;
        ntc_err = (uint8_t)((st->ntc_err & 0x04U) != 0U);
        break;
    default:
        app_display_key_put(2U, SEG_H);
        temp = st->temp_h;
        ntc_err = (uint8_t)((st->ntc_err & 0x08U) != 0U);
        break;
    }

    if (ntc_err != 0U) {
        app_display_key_put(4U, SEG_E);
        app_display_key_put(6U, SEG_r);
        app_display_key_put(8U, SEG_BLANK);
    } else {
        gui_show_temp(temp);
    }
    app_display_key_flush();
}

static void gui_normal_key(app_key_e key)
{
    if (key == APP_KEY_SET) {
        gui_enter(GUI_ST_MENU, 0U);
        s_menu = 0U;
        gui_set_page(GUI_MENU_BASE);
        LOG_INFO("gui", "menu %s", s_menu_name[0]);
    } else if (key == APP_KEY_ADD) {
        s_max_disp = !s_max_disp;
        LOG_INFO("gui", "display %s", s_max_disp ? "max" : "cycle");
    } else if (key == APP_KEY_FAN) {
        app_cfg_t *cfg = app_cfg();

        cfg->manual_fan = (uint16_t)((cfg->manual_fan + 1U) % 3U);
        (void)app_cfg_save();
        LOG_INFO("gui", "manual fan = %u", (unsigned)cfg->manual_fan);
    }
}

/* ============================== 任务 ============================== */

static void gui_entry(void *arg)
{
    (void)arg;

    for (;;) {
        app_key_e key = app_display_key_get();
        bool in_menu = (s_gui != GUI_ST_NORMAL) && (s_gui != GUI_ST_TEST);

        gui_control();
        gui_record();

        /* 长按 DEC：手动消音 */
        if (app_display_key_is_down(APP_KEY_DEC) &&
            (app_display_key_hold_ms(APP_KEY_DEC) >= GUI_SILENCE_MS)) {
            if (!s_mute) {
                s_mute = true;
                LOG_INFO("gui", "buzzer mute");
            }
        }

        /* SET+DEC 同时按住 6 秒：进入测试页（仅正常页） */
        if ((s_gui == GUI_ST_NORMAL) &&
            app_display_key_is_down(APP_KEY_SET) &&
            app_display_key_is_down(APP_KEY_DEC) &&
            (app_display_key_hold_ms(APP_KEY_SET) >= GUI_COMBO_MS) &&
            (app_display_key_hold_ms(APP_KEY_DEC) >= GUI_COMBO_MS)) {
            gui_enter(GUI_ST_TEST, 0U);
            gui_set_page(GUI_TEST_PAGE);
            app_relay_all_off();
            LOG_INFO("gui", "enter test page");
        }

        /* 按键分发 */
        if (key != APP_KEY_NONE) {
            s_idle_ms = 0U;
            if (s_gui == GUI_ST_TEST) {
                gui_test_key(key);
            } else if (in_menu) {
                gui_menu_key(key);
            } else {
                gui_normal_key(key);
            }
        } else {
            s_idle_ms += GUI_PERIOD_MS;
        }

        /* 超时退出 */
        if (in_menu && (s_idle_ms >= GUI_MENU_IDLE_MS)) {
            LOG_INFO("gui", "menu timeout");
            gui_menu_exit(true);
        }
        if ((s_gui == GUI_ST_TEST) && (s_idle_ms >= GUI_TEST_IDLE_MS)) {
            app_relay_all_off();
            app_device_set_alarm(false);
            s_fan_req = false;
            gui_enter(GUI_ST_NORMAL, 0U);
            gui_set_page(0U);
            LOG_INFO("gui", "exit test page");
        }

        /* 显示 */
        switch (s_gui) {
        case GUI_ST_NORMAL:
            s_disp_ms += GUI_PERIOD_MS;
            if (s_disp_ms >= GUI_CYCLE_MS) {
                s_disp_ms = 0U;
                s_disp_phase = (uint8_t)((s_disp_phase + 1U) % 4U);
            }
            gui_normal_draw();
            break;
        case GUI_ST_TEST:
            gui_test_draw();
            break;
        default:
            gui_menu_page_draw();
            break;
        }

        ros_sleep_ms(GUI_PERIOD_MS);
    }
}

void app_gui_init(void)
{
    s_gui = GUI_ST_NORMAL;
    s_menu = 0U;
    s_sub = 0U;
    s_idle_ms = 0U;
    s_disp_phase = 0U;
    s_disp_ms = 0U;
    s_max_disp = false;
    s_test_ms = 0U;
    s_mute = false;
    s_alarm_prev = false;
    s_fan_req = false;
    s_fan_cycle_ms = 0U;
    s_min_ms = 0U;
    s_record_ms = 0U;
    s_save_ms = 0U;
    s_dirty = false;

    (void)ros_task_create(&s_task, "gui", 4U, gui_entry, NULL,
                          s_stack, sizeof(s_stack));
    LOG_INFO("gui", "started");
}
