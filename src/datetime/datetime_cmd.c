/*
 * datetime_cmd.c - datetime 组件 roshell 命令（date）
 *
 * 读写内核 ros_rtc 的系统时间（硬件 RTC 优先，否则 1Hz 软件计时），
 * 并用 datetime 模块完成时间戳换算。
 */

#include "datetime_cmd.h"

#include "datetime.h"
#include "ros.h"
#include "command.h"
#include "ros_rtc.h"
#include "common.h"
#include "strconv.h"

static const char *const s_weekday_name[] = {
    "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"
};

/* 打印系统时间，并同步模块内的软件时钟 */
static void cmd_show(cmd_ctx_t *ctx, uint32_t ts)
{
    datetime_t dt;
    const char *src;
    const char *wd;

    if (timestamp_to_datetime((int64_t)ts, &dt) != 0) {
        return;
    }
    (void)datetime_set(&dt);

    wd = (dt.weekday < 7U) ? s_weekday_name[dt.weekday] : "?";
    switch (ros_rtc_source()) {
    case ROS_RTC_SOURCE_HW:   src = "hw";   break;
    case ROS_RTC_SOURCE_TICK: src = "tick"; break;
    default:                  src = "none"; break;
    }
    cmd_printf(ctx, "%04u-%02u-%02u %02u:%02u:%02u %s unix=%lu src=%s\n",
               (unsigned)dt.year, (unsigned)dt.month, (unsigned)dt.day,
               (unsigned)dt.hour, (unsigned)dt.minute, (unsigned)dt.second,
               wd, (unsigned long)ts, src);
}

static int date_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[96];
    char *argv[3];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 3);
    const char *action;
    const char *v1;
    uint32_t ts;
    int rc;

    action = (argc >= 1) ? argv[0] : NULL;
    v1 = (argc >= 2) ? argv[1] : NULL;

    if (action == NULL || str_icmp(action, "get")) {
        cmd_show(ctx, ros_rtc_get_timestamp());
        return 0;
    }
    if (!str_icmp(action, "set") || v1 == NULL) {
        cmd_printf(ctx, "usage: date [get] | date set <unix>\n");
        return -1;
    }

    if (!strconv_to_uint(v1, &ts)) {
        cmd_printf(ctx, "ERR: invalid unix time '%s'\n", v1);
        return -1;
    }

    rc = ros_rtc_set_timestamp(ts);
    if (rc != ROS_OK) {
        cmd_printf(ctx, "ERR: rtc backend unavailable (%d)\n", rc);
        return -1;
    }
    cmd_show(ctx, ts);
    return 0;
}

static const cmd_t s_date_def = {
    "date", "get / set system time", date_cmd_handler,
    NULL, NULL, NULL, NULL
};

int datetime_cmd_register(void)
{
    static bool registered;

    if (registered) {
        return 0;
    }
    if (cmd_register(&s_date_def) != 0) {
        return -1;
    }
    registered = true;
    return 0;
}
