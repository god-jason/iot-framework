/*
 * app_gui.c - 温控状态机、风扇/报警/跳闸逻辑、显示与菜单
 *
 * 显示布局（TM1668 显存）：
 *   ram[0]  指示灯字节（APP_LED_*）
 *   ram[2]  相位/菜单字符位（A / b / C / H / P）
 *   ram[4]  个位（显示 0.1℃ 时在此位带小数点）
 *   ram[6]  十位
 *   ram[8]  百位（负数时显示负号）
 *   ram[10] 横线
 */

#include "app_gui.h"

#include "app_cfg.h"
#include "app_device.h"
#include "app_display_key.h"
#include "app_relay.h"
#include "app_sensor.h"

#include "common.h"
#include "log.h"
#include "ros.h"

/* 任务周期 */
#define GUI_PERIOD_MS       100U
#define GUI_STACK_SIZE      1024U

/* 正常显示轮换：每 2 秒换一相 */
#define GUI_CYCLE_MS        2000U

/* 阈值回差 0.5℃ */
#define GUI_HYST            5

/* 长按门限 */
#define GUI_LONG_MS         2000U

/* 测试模式每个输出的时长 */
#define GUI_TEST_STEP_MS    1000U

/* 七段码补充字符 */
#define SEG_P               0xBCU
#define SEG_A               0xBDU
#define SEG_b               0xCDU
#define SEG_C               0xD8U
#define SEG_H               0xADU
#define SEG_d               0xE5U
#define SEG_E               0xDCU
#define SEG_r               0x84U
#define SEG_t               0xCCU
#define SEG_S               0x5DU
#define SEG_BLANK           0x00U
#define SEG_DASH            0x04U
#define SEG_DP              0x02U

static ros_task_t s_task;
static uint8_t    s_stack[GUI_STACK_SIZE];

/* 显示/菜单状态 */
static uint8_t  s_disp_phase;       /* 0..3 = A/B/C/H */
static uint32_t s_disp_ms;
static uint8_t  s_menu_idx;         /* 0 = 不在菜单；1..N = 第 N 个参数 */
static uint8_t  s_test;             /* 非 0 = 测试模式 */
static uint32_t s_test_ms;
static uint8_t  s_long_done;        /* 位图：已处理过的长按 */

/* 温控中间状态 */
static bool     s_fan_req;
static uint32_t s_fan_cycle_ms;

/* ============================== 显示工具 ============================== */

/* 3 位数字位显示 0.1℃ 单位的数值（如 250 -> 25.0） */
static void gui_show_tenths(uint16_t tenths)
{
    app_display_key_put(4U, app_seg_digits[tenths % 10U]);
    app_display_key_put(6U, (uint8_t)(app_seg_digits[(tenths / 10U) % 10U] | SEG_DP));
    app_display_key_put(8U, ((tenths / 100U) != 0U)
                             ? app_seg_digits[(tenths / 100U) % 10U] : SEG_BLANK);
}

/* 3 位整数显示（不带小数点） */
static void gui_show_int(uint16_t value)
{
    uint8_t ones = (uint8_t)(value % 10U);
    uint8_t tens = (uint8_t)((value / 10U) % 10U);
    uint8_t hund = (uint8_t)((value / 100U) % 10U);

    app_display_key_put(4U, app_seg_digits[ones]);
    app_display_key_put(6U, ((tens != 0U) || (hund != 0U)) ? app_seg_digits[tens] : SEG_BLANK);
    app_display_key_put(8U, (hund != 0U) ? app_seg_digits[hund] : SEG_BLANK);
}

/* 温度显示：<100℃ 用 0.1℃（xx.x），否则取整显示（xxx） */
static void gui_show_temp(int16_t temp)
{
    uint16_t v;

    if (temp < 0) {
        app_display_key_put(8U, SEG_DASH);
        v = (uint16_t)(-temp);
        app_display_key_put(6U, 0U);
        app_display_key_put(4U, 0U);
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

/* 指示灯字节 */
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
    app_display_key_put(0U, led);
    app_display_key_put(10U, SEG_DASH);
}

/* ============================== 温控逻辑 ============================== */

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

/* 每 100ms：采集 -> 判定 -> 输出 */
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

    app_sensor_get(t, err);
    for (i = 0U; i < (uint8_t)APP_NTC_COUNT; i++) {
        if (err[i] != 0U) {
            ntc_err |= (uint8_t)(1U << i);
        }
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
    app_relay_set(APP_RELAY_DOOR, door);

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

        /* 循环停：需要散热时，运行 fan_cycle_min 分钟再停同样时长 */
        if (cfg->fan_cycle_min > 0U) {
            uint32_t half = (uint32_t)cfg->fan_cycle_min * 60000UL;

            s_fan_cycle_ms += GUI_PERIOD_MS;
            if (s_fan_cycle_ms >= (half * 2U)) {
                s_fan_cycle_ms = 0U;
            }
            need = need && (s_fan_cycle_ms < half);
        } else {
            s_fan_cycle_ms = 0U;
        }
        s_fan_req = need;
    }
    app_relay_set(APP_RELAY_FAN, s_fan_req);
    st->fan_run = s_fan_req ? 1U : 0U;
    if (s_fan_req) {
        st->flag |= APP_ST_FAN;
    } else {
        st->flag &= (uint16_t)~APP_ST_FAN;
    }

    /* ---------- 过温报警 / 跳闸（带回差） ---------- */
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

    /* 开门跳闸（可配置使能） */
    if ((cfg->door_enable != 0U) && door) {
        trip = true;
    }

    if (alarm) {
        st->flag |= APP_ST_ALARM;
    } else {
        st->flag &= (uint16_t)~APP_ST_ALARM;
    }
    app_relay_set(APP_RELAY_OVER_TEMP, alarm);

    if (trip) {
        st->flag |= APP_ST_TRIP;
    } else {
        st->flag &= (uint16_t)~APP_ST_TRIP;
    }
    app_relay_set(APP_RELAY_TRIP, trip);

    /* ---------- 故障：NTC 异常 ---------- */
    {
        bool fault = (ntc_err != 0U);

        if (fault) {
            st->flag |= APP_ST_FAULT;
        } else {
            st->flag &= (uint16_t)~APP_ST_FAULT;
        }
        app_relay_set(APP_RELAY_FAULT, fault);
    }

    /* ---------- 蜂鸣器：报警/跳闸/故障常鸣 ---------- */
    {
        bool beep = alarm || trip || (ntc_err != 0U);

        if (beep) {
            st->flag |= APP_ST_BUZZER;
        } else {
            st->flag &= (uint16_t)~APP_ST_BUZZER;
        }
        app_device_set_alarm(beep);
    }
}

/* ============================== 测试模式 ============================== */

/* 依次驱动 5 路继电器与蜂鸣器，验证输出通路 */
static void gui_test_step(void)
{
    uint8_t step;

    s_test_ms += GUI_PERIOD_MS;
    step = (uint8_t)((s_test_ms / GUI_TEST_STEP_MS) % 6U);

    app_relay_set(APP_RELAY_FAN, step == 0U);
    app_relay_set(APP_RELAY_TRIP, step == 1U);
    app_relay_set(APP_RELAY_OVER_TEMP, step == 2U);
    app_relay_set(APP_RELAY_FAULT, step == 3U);
    app_relay_set(APP_RELAY_DOOR, step == 4U);
    app_device_set_alarm(step == 5U);

    app_display_key_clear();
    app_display_key_put(2U, SEG_t);
    app_display_key_put(4U, app_seg_digits[step]);
    app_display_key_put(6U, SEG_S);
    app_display_key_put(8U, SEG_t);
    app_display_key_flush();
}

/* ============================== 菜单 ============================== */

/* 菜单项名称（与 APP_CFG_FIELDS 顺序一致） */
static const char *const s_menu_name[] = {
    "P00 fan start", "P01 fan stop", "P02 alarm", "P03 trip",
    "P04 cal A", "P05 cal B", "P06 cal C", "P07 cal H",
    "P08 fan cycle", "P09 manual fan", "P10 door trip", "P11 addr"
};

/* 菜单标识字符（3 位数字位的最左位显示） */
static const uint8_t s_menu_char[] = {
    SEG_P, SEG_P, SEG_P, SEG_P, SEG_A, SEG_b, SEG_C, SEG_H,
    SEG_t, SEG_S, SEG_d, SEG_A
};

static void gui_menu_show(void)
{
    uint16_t *words = (uint16_t *)app_cfg();
    uint32_t item = (uint32_t)s_menu_idx - 1U;

    app_display_key_clear();
    gui_show_leds(app_state());
    app_display_key_put(2U, s_menu_char[item]);
    gui_show_int(words[item]);
    app_display_key_flush();
}

static void gui_menu_adjust(int8_t delta)
{
    uint16_t *words = (uint16_t *)app_cfg();
    uint32_t item = (uint32_t)s_menu_idx - 1U;
    int32_t v;

    if (item >= app_cfg_field_count()) {
        return;
    }
    /* 温度类字段（前 8 个）步进 1℃ = 10 个 0.1 单位，其余步进 1 */
    v = (int32_t)words[item];
    v += (item < 8U) ? ((int32_t)delta * 10) : (int32_t)delta;
    if (v < 0) {
        v = 0;
    }
    if (v > 65535) {
        v = 65535;
    }
    words[item] = (uint16_t)v;
}

static void gui_menu_enter(void)
{
    s_menu_idx = 1U;
    app_state()->menu = s_menu_idx;
    LOG_INFO("gui", "menu %s", s_menu_name[0]);
}

static void gui_menu_exit(bool save)
{
    if (save) {
        (void)app_cfg_save();
        LOG_INFO("gui", "menu saved");
    } else {
        app_cfg_reload();
        LOG_INFO("gui", "menu cancel");
    }
    s_menu_idx = 0U;
    app_state()->menu = 0U;
}

/* SET：切到下一项，最后一项再按保存退出 */
static void gui_menu_next(void)
{
    uint32_t n = app_cfg_field_count();

    if ((uint32_t)s_menu_idx >= n) {
        gui_menu_exit(true);
        return;
    }
    s_menu_idx++;
    app_state()->menu = s_menu_idx;
    if ((uint32_t)s_menu_idx <= n) {
        LOG_INFO("gui", "menu %s", s_menu_name[s_menu_idx - 1U]);
    }
}

/* ============================== 正常显示 ============================== */

static void gui_show_normal(void)
{
    const app_state_t *st = app_state();
    int16_t temp;
    uint8_t ntc_err;

    app_display_key_clear();
    gui_show_leds(st);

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

/* ============================== 任务 ============================== */

static void gui_entry(void *arg)
{
    (void)arg;

    for (;;) {
        app_key_e key = app_display_key_get();

        gui_control();

        /* 长按 SET：正常显示时进测试模式 */
        if (app_display_key_is_down(APP_KEY_SET) &&
            (app_display_key_hold_ms(APP_KEY_SET) >= GUI_LONG_MS)) {
            if ((s_long_done & 0x01U) == 0U) {
                s_long_done |= 0x01U;
                if ((s_menu_idx == 0U) && (s_test == 0U)) {
                    s_test = 1U;
                    s_test_ms = 0U;
                    LOG_INFO("gui", "enter test mode");
                }
            }
        } else {
            s_long_done &= (uint8_t)~0x01U;
        }

        /* 长按 FAN：正常显示时切换手动风扇 0->1->2->0 */
        if (app_display_key_is_down(APP_KEY_FAN) &&
            (app_display_key_hold_ms(APP_KEY_FAN) >= GUI_LONG_MS)) {
            if ((s_long_done & 0x02U) == 0U) {
                s_long_done |= 0x02U;
                if (s_menu_idx == 0U) {
                    app_cfg_t *cfg = app_cfg();

                    cfg->manual_fan = (uint16_t)((cfg->manual_fan + 1U) % 3U);
                    (void)app_cfg_save();
                    LOG_INFO("gui", "manual fan = %u", (unsigned)cfg->manual_fan);
                }
            }
        } else {
            s_long_done &= (uint8_t)~0x02U;
        }

        /* 短按事件 */
        if (key != APP_KEY_NONE) {
            if (s_test != 0U) {
                s_test = 0U;
                app_device_set_alarm(false);
                app_relay_all_off();
                s_fan_req = false;
                LOG_INFO("gui", "exit test mode");
            } else if (s_menu_idx == 0U) {
                if (key == APP_KEY_SET) {
                    gui_menu_enter();
                }
            } else {
                switch (key) {
                case APP_KEY_SET:
                    gui_menu_next();
                    break;
                case APP_KEY_ADD:
                    gui_menu_adjust(+1);
                    break;
                case APP_KEY_DEC:
                    gui_menu_adjust(-1);
                    break;
                default:
                    gui_menu_exit(false);
                    break;
                }
            }
        }

        /* 显示 */
        if (s_test != 0U) {
            gui_test_step();
        } else if (s_menu_idx != 0U) {
            gui_menu_show();
        } else {
            s_disp_ms += GUI_PERIOD_MS;
            if (s_disp_ms >= GUI_CYCLE_MS) {
                s_disp_ms = 0U;
                s_disp_phase = (uint8_t)((s_disp_phase + 1U) % 4U);
            }
            gui_show_normal();
        }

        ros_sleep_ms(GUI_PERIOD_MS);
    }
}

void app_gui_init(void)
{
    s_disp_phase = 0U;
    s_disp_ms = 0U;
    s_menu_idx = 0U;
    s_test = 0U;
    s_test_ms = 0U;
    s_long_done = 0U;
    s_fan_req = false;
    s_fan_cycle_ms = 0U;

    (void)ros_task_create(&s_task, "gui", 4U, gui_entry, NULL,
                          s_stack, sizeof(s_stack));
    LOG_INFO("gui", "started");
}
