/*
 * motor_cmd.c - motor 组件 roshell 命令（motor <id> speed|dir|stop|info）
 *
 * 实例由 motor_init() 调用 motor_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "motor_cmd.h"

#include "ros.h"
#include "common.h"
#include "strconv.h"
#include "command.h"

#define MOTOR_CMD_MAX 8U

static motor_t *s_motors[MOTOR_CMD_MAX];
static uint8_t s_motor_count;
static bool s_motor_cmd_ready;

static int motor_cmd_index(const motor_t *motor)
{
    uint8_t i;

    for (i = 0U; i < s_motor_count; i++) {
        if (s_motors[i] == motor) {
            return (int)i;
        }
    }
    return -1;
}

static int motor_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[96];
    char *argv[4];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 4);
    uint32_t id;
    const char *action;
    const char *value;
    motor_t *motor;
    int32_t v = 0;
    int rc;

    if (argc < 2 || !cmd_arg_uint(argv[0], &id)) {
        cmd_printf(ctx, "usage: motor <id> speed <n> | dir <0-3> | stop | info\n");
        return -1;
    }
    if (id >= s_motor_count || s_motors[id] == NULL) {
        cmd_printf(ctx, "motor %u not found\n", (unsigned)id);
        return -1;
    }
    motor = s_motors[id];
    action = argv[1];
    value = (argc >= 3) ? argv[2] : NULL;

    if (str_icmp(action, "speed")) {
        if (value == NULL || !strconv_to_int(value, &v)) {
            cmd_printf(ctx, "usage: motor <id> speed <n>\n");
            return -1;
        }
        rc = motor_set_speed(motor, v);
    } else if (str_icmp(action, "dir")) {
        if (value == NULL || !strconv_to_int(value, &v) ||
            v < MOTOR_STOPPED || v > MOTOR_BRAKING) {
            cmd_printf(ctx, "usage: motor <id> dir <0-3>\n");
            return -1;
        }
        rc = motor_set_direction(motor, (motor_direction_e)v);
    } else if (str_icmp(action, "stop")) {
        rc = motor_stop(motor);
    } else if (str_icmp(action, "info")) {
        LOG_INFO("motor", "motor[%u] speed=%ld max=%ld dir=%d", (unsigned)id,
              (long)motor->speed, (long)motor->max_speed,
              (int)motor->direction);
        return 0;
    } else {
        cmd_printf(ctx, "motor: unknown action '%s'\n", action);
        return -1;
    }

    if (rc != 0) {
        cmd_printf(ctx, "motor[%u] %s failed\n", (unsigned)id, action);
        return -1;
    }
    return 0;
}

static const cmd_t s_motor_def = {
    "motor", "motor control", motor_cmd_handler, NULL, NULL, NULL, NULL
};

void motor_cmd_register(void)
{
    if (s_motor_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_motor_cmd_ready = true;
    (void)cmd_register(&s_motor_def);
}

void motor_cmd_add(motor_t *motor)
{
    if (motor_cmd_index(motor) >= 0 || s_motor_count >= MOTOR_CMD_MAX) {
        return;
    }
    s_motors[s_motor_count++] = motor;
    motor_cmd_register();               /* 兜底：应用未显式注册时仍可用 */
}
