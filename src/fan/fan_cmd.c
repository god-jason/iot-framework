/*
 * fan_cmd.c - fan 组件 roshell 命令（fan <id> [duty]）
 *
 * 实例由 fan_init() 调用 fan_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "fan_cmd.h"

#include "ros.h"
#include "common.h"
#include "command.h"

#define FAN_CMD_MAX 8U

static fan_t *s_fans[FAN_CMD_MAX];
static uint8_t s_fan_count;
static bool s_fan_cmd_ready;

static int fan_cmd_index(const fan_t *fan)
{
    uint8_t i;

    for (i = 0U; i < s_fan_count; i++) {
        if (s_fans[i] == fan) {
            return (int)i;
        }
    }
    return -1;
}

static int fan_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[64];
    char *argv[3];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 3);
    uint32_t id;
    uint32_t duty = 0U;
    fan_t *fan;

    if (argc < 1 || !cmd_arg_uint(argv[0], &id)) {
        cmd_printf(ctx, "usage: fan <id> [duty]\n");
        return -1;
    }
    if (id >= s_fan_count || s_fans[id] == NULL) {
        cmd_printf(ctx, "fan %u not found\n", (unsigned)id);
        return -1;
    }
    fan = s_fans[id];

    if (argc < 2 || !cmd_arg_uint(argv[1], &duty)) {
        cmd_printf(ctx, "fan[%u] duty=%u rpm=%u\n", (unsigned)id,
                   (unsigned)fan->duty, (unsigned)fan->rpm);
        return 0;
    }
    if (fan_set_speed(fan, (uint16_t)duty) != 0) {
        cmd_printf(ctx, "fan[%u] set duty failed\n", (unsigned)id);
        return -1;
    }
    cmd_printf(ctx, "fan[%u] duty=%u rpm=%u\n", (unsigned)id,
               (unsigned)fan->duty, (unsigned)fan->rpm);
    return 0;
}

static const cmd_t s_fan_def = {
    "fan", "fan duty / rpm", fan_cmd_handler, NULL, NULL, NULL, NULL
};

void fan_cmd_register(void)
{
    if (s_fan_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_fan_cmd_ready = true;
    (void)cmd_register(&s_fan_def);
}

void fan_cmd_add(fan_t *fan)
{
    if (fan_cmd_index(fan) >= 0 || s_fan_count >= FAN_CMD_MAX) {
        return;
    }
    s_fans[s_fan_count++] = fan;
    fan_cmd_register();                 /* 兜底：应用未显式注册时仍可用 */
}
