/*
 * servo_cmd.c - servo 组件 roshell 命令（servo <id> [angle]）
 *
 * 实例由 servo_init() 调用 servo_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "servo_cmd.h"

#include "ros.h"
#include "common.h"
#include "command.h"

#define SERVO_CMD_MAX 8U

static servo_t *s_servos[SERVO_CMD_MAX];
static uint8_t s_servo_count;
static bool s_servo_cmd_ready;

static int servo_cmd_index(const servo_t *servo)
{
    uint8_t i;

    for (i = 0U; i < s_servo_count; i++) {
        if (s_servos[i] == servo) {
            return (int)i;
        }
    }
    return -1;
}

static int servo_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[64];
    char *argv[3];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 3);
    uint32_t id;
    uint32_t angle = 0U;
    servo_t *servo;

    if (argc < 1 || !cmd_arg_uint(argv[0], &id)) {
        cmd_printf(ctx, "usage: servo <id> [angle]\n");
        return -1;
    }
    if (id >= s_servo_count || s_servos[id] == NULL) {
        cmd_printf(ctx, "servo %u not found\n", (unsigned)id);
        return -1;
    }
    servo = s_servos[id];

    if (argc < 2 || !cmd_arg_uint(argv[1], &angle)) {
        LOG_INFO("servo", "servo[%u] angle=%u range=%u..%u", (unsigned)id,
              (unsigned)servo->angle, (unsigned)servo->min_angle,
              (unsigned)servo->max_angle);
        return 0;
    }
    if (servo_set_angle(servo, (uint16_t)angle) != 0) {
        cmd_printf(ctx, "servo[%u] set angle failed\n", (unsigned)id);
        return -1;
    }
    return 0;
}

static const cmd_t s_servo_def = {
    "servo", "servo angle control", servo_cmd_handler, NULL, NULL, NULL, NULL
};

void servo_cmd_register(void)
{
    if (s_servo_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_servo_cmd_ready = true;
    (void)cmd_register(&s_servo_def);
}

void servo_cmd_add(servo_t *servo)
{
    if (servo_cmd_index(servo) >= 0 || s_servo_count >= SERVO_CMD_MAX) {
        return;
    }
    s_servos[s_servo_count++] = servo;
    servo_cmd_register();               /* 兜底：应用未显式注册时仍可用 */
}
