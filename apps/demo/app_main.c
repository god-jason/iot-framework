/* robotos 综合示例：LED 闪烁 + roshell 命令行。
 *
 * 本文件实现 app_main()，由 platforms/pc/pc_main.c 创建为独立任务；
 * 创建 LED 任务与 roshell 会话后返回（任务结束），应用靠这些任务继续运行；
 * 支持 exit（退回监听）与 quit（结束进程，ros_stop 返回 main）。
 */
#include "ros.h"
#include "common.h"
#include "roshell.h"
#include "roshell_repl.h"
#include "led.h"
#include "app.h"
#include "app_cmd.h"
#include "version.h"

#include <stdio.h>

static ros_task_t s_led_task;
static uint8_t s_led_stack[1024];
static led_t s_led;

/* LED 每 500ms 翻转一次 */
static void led_entry(void *arg)
{
    (void)arg;
    for (;;) {
        led_toggle(&s_led);
        ros_sleep_ms(500U);
    }
}

void app_main(void *arg)
{
    (void)arg;

    version_print();

    led_init(&s_led, 0, 1);

    printf("robotos demo ready\n");

    app_cmd_register();                 /* 应用命令统一注册（app_cmd.c） */
    if (rs_platform_start("pc-demo") != 0) {
        printf("roshell start failed\n");
        app_set_exit_code(1);
        return;
    }

    (void)ros_task_create(&s_led_task, "led", 5U, led_entry, NULL,
                          s_led_stack, sizeof(s_led_stack));
}
