/*
 * app_device.c - 门信号输入（PA15）与蜂鸣器（PC7）
 *
 * 蜂鸣器由 10ms 任务统一驱动：
 *   - 按键短鸣 40ms；
 *   - 开机提示音 3 声（80ms 响 / 120ms 停）；
 *   - 报警 500ms 响 / 500ms 停循环。
 * 板载 LED（PC13）已删除，不再驱动。
 */

#include "app_device.h"

#include "common.h"
#include "hal_gpio.h"
#include "log.h"
#include "ros.h"

/* 引脚 */
#define DEV_BUZZER_PIN      HAL_PIN(1, 12)  /* PB12 */
#define DEV_DOOR_IN_PIN     HAL_PIN(0, 15)  /* PA15 */

/* 蜂鸣器有效电平（低电平响的蜂鸣器改成 HAL_GPIO_LOW） */
#define DEV_BUZZER_ON       HAL_GPIO_HIGH
#define DEV_BUZZER_OFF      HAL_GPIO_LOW

/* 门开关有效电平：上拉输入，开关接地表示门开 */
#define DEV_DOOR_OPEN_LEVEL HAL_GPIO_LOW

#define DEV_TICK_MS         10U
#define DEV_STACK_SIZE      512U

/* 蜂鸣器节奏 */
#define DEV_BEEP_KEY_MS     40U
#define DEV_BOOT_ON_MS      80U
#define DEV_BOOT_OFF_MS     120U
#define DEV_BOOT_TIMES      3U
#define DEV_ALARM_ON_MS     500U
#define DEV_ALARM_OFF_MS    500U

static bool     s_alarm;
static uint32_t s_key_beep_ms;
static uint32_t s_boot_left;        /* 剩余开机鸣叫次数 */
static uint32_t s_boot_ms;
static bool     s_boot_phase_on;
static uint32_t s_alarm_ms;
static bool     s_alarm_phase_on;
static bool     s_buzzer_out;

static ros_task_t s_task;
static uint8_t    s_stack[DEV_STACK_SIZE];

/* 输出任务：每 10ms 推进蜂鸣器节拍 */
static void dev_entry(void *arg)
{
    (void)arg;

    for (;;) {
        bool out = false;

        /* 1) 按键短鸣优先级最高 */
        if (s_key_beep_ms > DEV_TICK_MS) {
            s_key_beep_ms -= DEV_TICK_MS;
            out = true;
        } else if (s_key_beep_ms > 0U) {
            s_key_beep_ms = 0U;
        }

        /* 2) 开机提示音 */
        if (!out && (s_boot_left > 0U)) {
            s_boot_ms += DEV_TICK_MS;
            if (s_boot_phase_on) {
                out = true;
                if (s_boot_ms >= DEV_BOOT_ON_MS) {
                    s_boot_ms = 0U;
                    s_boot_phase_on = false;
                }
            } else if (s_boot_ms >= DEV_BOOT_OFF_MS) {
                s_boot_ms = 0U;
                s_boot_phase_on = true;
                s_boot_left--;
            }
        }

        /* 3) 报警长鸣 */
        if (!out && s_alarm) {
            s_alarm_ms += DEV_TICK_MS;
            if (s_alarm_phase_on) {
                out = true;
                if (s_alarm_ms >= DEV_ALARM_ON_MS) {
                    s_alarm_ms = 0U;
                    s_alarm_phase_on = false;
                }
            } else if (s_alarm_ms >= DEV_ALARM_OFF_MS) {
                s_alarm_ms = 0U;
                s_alarm_phase_on = true;
            }
        }

        if (out != s_buzzer_out) {
            s_buzzer_out = out;
            (void)hal_gpio_write(DEV_BUZZER_PIN, out ? DEV_BUZZER_ON : DEV_BUZZER_OFF);
        }

        ros_sleep_ms(DEV_TICK_MS);
    }
}

void app_device_init(void)
{
    hal_gpio_config_t cfg;

    /* 蜂鸣器：推挽输出，初始关闭 */
    cfg.mode = HAL_GPIO_MODE_OUTPUT;
    cfg.output = HAL_GPIO_OUTPUT_PP;
    cfg.pull = HAL_GPIO_NOPULL;
    cfg.speed = HAL_GPIO_SPEED_LOW;
    cfg.alternate = 0U;
    cfg.initial_level = DEV_BUZZER_OFF;
    (void)hal_gpio_init(DEV_BUZZER_PIN, &cfg);

    /* 门开关：上拉输入（JTAG 已在 board_init 关闭，PA15 作普通输入） */
    cfg.mode = HAL_GPIO_MODE_INPUT;
    cfg.pull = HAL_GPIO_PULLUP;
    cfg.initial_level = HAL_GPIO_HIGH;
    (void)hal_gpio_init(DEV_DOOR_IN_PIN, &cfg);

    s_alarm = false;
    s_key_beep_ms = 0U;
    s_alarm_ms = 0U;
    s_alarm_phase_on = true;
    s_boot_left = DEV_BOOT_TIMES;
    s_boot_ms = 0U;
    s_boot_phase_on = true;
    s_buzzer_out = false;

    (void)ros_task_create(&s_task, "dev", 2U, dev_entry, NULL,
                          s_stack, sizeof(s_stack));
    LOG_INFO("dev", "door(PA15) + buzzer(PB12) ready");
}

bool app_device_door_open(void)
{
    hal_gpio_level_e level = HAL_GPIO_LOW;

    if (hal_gpio_read(DEV_DOOR_IN_PIN, &level) != HAL_OK) {
        return false;
    }
    return (level == DEV_DOOR_OPEN_LEVEL);
}

void app_device_beep_key(void)
{
    s_key_beep_ms = DEV_BEEP_KEY_MS;
}

void app_device_set_alarm(bool on)
{
    s_alarm = on;
    if (!on) {
        s_alarm_ms = 0U;
        s_alarm_phase_on = true;
    }
}
