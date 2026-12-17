/*
 * app_display_key.c - TM1668 显存 + 4 键扫描
 *
 * 按键矩阵（TM1668 读回的 5 字节）：
 *   SET = buf[0] bit3，ADD = buf[1] bit0，DEC = buf[1] bit3，FAN = buf[2] bit0
 * 位为 1 表示按下。
 */

#include "app_display_key.h"

#include "app_cfg.h"
#include "app_device.h"

#include "common.h"
#include "log.h"
#include "ros.h"
#include "tm1668.h"

#include <string.h>

/* 面板连线：CS/CLK/DAT = PB5/PB6/PB7 */
#define DK_CS_PIN           HAL_PIN(1, 5)
#define DK_CLK_PIN          HAL_PIN(1, 6)
#define DK_DAT_PIN          HAL_PIN(1, 7)
#define DK_PULSE_WIDTH      2U              /* 显示脉宽 2 = 4/16 */

#define DK_TICK_MS          20U
#define DK_DEBOUNCE         2U
#define DK_STACK_SIZE       768U

const uint8_t app_seg_digits[10] = {
    0xF9U, 0x21U, 0xF4U, 0x75U, 0x2DU,
    0x5DU, 0xDDU, 0x31U, 0xFDU, 0x7DU,
};

static uint8_t        s_ram[TM1668_RAM_SIZE];
static uint8_t        s_shadow[TM1668_RAM_SIZE];   /* 已刷到屏上的内容 */
static tm1668_handle_t s_dev;
static ros_mutex_t    s_bus_lock;                  /* 显示刷新与读键共用一条总线 */
static ros_task_t     s_task;
static uint8_t        s_stack[DK_STACK_SIZE];

/* 按键状态：索引与 app_key_e 对齐（1..4） */
static uint8_t  s_down[5];
static uint32_t s_hold_ms[5];
static app_key_e s_event;

/* 读回的按键原始字节，调试用 */
static uint8_t s_raw[TM1668_KEY_BYTES];

static app_key_e dk_decode(const uint8_t *buf)
{
    if ((buf[0] & 0x08U) != 0U) {
        return APP_KEY_SET;
    }
    if ((buf[1] & 0x01U) != 0U) {
        return APP_KEY_ADD;
    }
    if ((buf[1] & 0x08U) != 0U) {
        return APP_KEY_DEC;
    }
    if ((buf[2] & 0x01U) != 0U) {
        return APP_KEY_FAN;
    }
    return APP_KEY_NONE;
}

static void dk_entry(void *arg)
{
    uint8_t keys[TM1668_KEY_BYTES] = { 0U };
    uint8_t last[TM1668_KEY_BYTES] = { 0U };
    uint8_t same = 0U;
    uint8_t i;
    uint8_t held_log = 0U;

    (void)arg;

    for (;;) {
        (void)ros_mutex_lock(&s_bus_lock, ROS_TIMEOUT_FOREVER);
        (void)tm1668_read_keys(&s_dev, keys, sizeof(keys));
        (void)ros_mutex_unlock(&s_bus_lock);

        if (memcmp(keys, last, sizeof(keys)) == 0) {
            if (same < 10U) {
                same++;
            }
        } else {
            memcpy(last, keys, sizeof(keys));
            same = 0U;
        }

        if (same >= DK_DEBOUNCE) {
            app_key_e pressed = dk_decode(keys);

            memcpy(s_raw, keys, sizeof(s_raw));
            app_state()->key = (uint16_t)pressed;

            /* 稳定变化时打印原始字节，便于核对键位矩阵 */
            if (same == DK_DEBOUNCE) {
                LOG_INFO("key", "raw=%02X %02X %02X %02X %02X -> %u",
                         keys[0], keys[1], keys[2], keys[3], keys[4],
                         (unsigned)pressed);
            }

            /* 有键按住时每秒再报一次，便于不依赖时序观察 */
            if ((held_log % 50U) == 0U) {
                if ((keys[0] | keys[1] | keys[2] | keys[3] | keys[4]) != 0U) {
                    LOG_INFO("key", "held %02X %02X %02X %02X %02X -> %u",
                             keys[0], keys[1], keys[2], keys[3], keys[4],
                             (unsigned)pressed);
                }
            }
            held_log++;

            for (i = 1U; i <= 4U; i++) {
                uint8_t down = (pressed == (app_key_e)i) ? 1U : 0U;

                if (down != 0U) {
                    if (s_down[i] == 0U) {
                        s_event = (app_key_e)i;         /* 按下沿：产生事件 */
                        app_device_beep_key();
                    }
                    if (s_hold_ms[i] < 60000U) {
                        s_hold_ms[i] += DK_TICK_MS;
                    }
                } else {
                    s_hold_ms[i] = 0U;
                }
                s_down[i] = down;
            }
        }

        ros_sleep_ms(DK_TICK_MS);
    }
}

/* 开机显示自检：全亮 1s，然后逐个字节点亮（日志同步打印位置号），
 * 用于核对显存地址与面板物理位/数码管的对应关系。 */
#define DK_SELFTEST_ON      1
#define DK_SELFTEST_STEP_MS 800U

static void dk_selftest(void)
{
#if DK_SELFTEST_ON
    uint8_t pos;

    memset(s_ram, 0xFF, sizeof(s_ram));
    (void)tm1668_show(&s_dev);
    LOG_INFO("disp", "selftest all-on");
    ros_sleep_ms(1000U);

    for (pos = 0U; pos < TM1668_RAM_SIZE; pos++) {
        memset(s_ram, 0x00, sizeof(s_ram));
        s_ram[pos] = 0xFFU;
        (void)tm1668_show(&s_dev);
        LOG_INFO("disp", "selftest pos=%u", (unsigned)pos);
        ros_sleep_ms(DK_SELFTEST_STEP_MS);
    }

    /* 全字节点亮：14 个显存字节全部 0xFF，面板上存在的段都应亮起 */
    memset(s_ram, 0xFF, sizeof(s_ram));
    (void)tm1668_show(&s_dev);
    LOG_INFO("disp", "selftest all-digits");
    ros_sleep_ms(2000U);

    memset(s_ram, 0x00, sizeof(s_ram));
    (void)tm1668_show(&s_dev);
    LOG_INFO("disp", "selftest done");
#endif
}

void app_display_key_init(void)
{
    tm1668_config_t cfg;

    cfg.cs = DK_CS_PIN;
    cfg.clk = DK_CLK_PIN;
    cfg.dat = DK_DAT_PIN;
    cfg.ram = s_ram;
    cfg.ram_len = sizeof(s_ram);
    cfg.pulse_width = DK_PULSE_WIDTH;

    if (tm1668_init(&s_dev, &cfg) != HAL_OK) {
        LOG_ERROR("disp", "tm1668 init failed");
        return;
    }

    (void)ros_mutex_init(&s_bus_lock);
    dk_selftest();
    /* 自检结束时显存已清空，这里让影子缓冲失效以强制首次刷新 */
    memset(s_shadow, 0xFF, sizeof(s_shadow));

    (void)ros_task_create(&s_task, "key", 3U, dk_entry, NULL,
                          s_stack, sizeof(s_stack));
    LOG_INFO("disp", "tm1668 key panel ready");
}

void app_display_key_clear(void)
{
    memset(s_ram, 0, sizeof(s_ram));
}

void app_display_key_put(uint8_t pos, uint8_t seg)
{
    if (pos < sizeof(s_ram)) {
        s_ram[pos] = seg;
    }
}

void app_display_key_flush(void)
{
    /* 内容没变就不重复写显存：TM1668 自带扫描显示，重写只会增加总线冲突 */
    (void)ros_mutex_lock(&s_bus_lock, ROS_TIMEOUT_FOREVER);
    if (memcmp(s_ram, s_shadow, sizeof(s_ram)) != 0) {
        (void)tm1668_show(&s_dev);
        memcpy(s_shadow, s_ram, sizeof(s_ram));
    }
    (void)ros_mutex_unlock(&s_bus_lock);
}

app_key_e app_display_key_get(void)
{
    app_key_e ev = s_event;

    s_event = APP_KEY_NONE;
    return ev;
}

bool app_display_key_is_down(app_key_e key)
{
    if ((key < APP_KEY_SET) || (key > APP_KEY_FAN)) {
        return false;
    }
    return s_down[key] != 0U;
}

uint32_t app_display_key_hold_ms(app_key_e key)
{
    if ((key < APP_KEY_SET) || (key > APP_KEY_FAN)) {
        return 0U;
    }
    return s_hold_ms[key];
}
