/*
 * motor_cmd.c - motor 组件 roshell 命令（motor <id> speed|dir|stop|info）
 *
 * 实例由 motor_init() 调用 motor_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "motor_cmd.h"

#include "ros.h"
#include "common.h"
#include "command.h"

#define MOTOR_CMD_MAX 8U

static motor_t *s_motors[MOTOR_CMD_MAX];
static uint8_t s_motor_count;
static bool s_motor_cmd_ready;

/*
 * 按对象指针查找已登记的下标。
 * 参数：motor 电机对象。
 * 返回：命中返回下标（>=0）；未登记返回 -1。
 * 说明：按指针同一性比较，用于 add 去重与命令按 id 定位实例；
 *       只遍历前 s_motor_count 项，未初始化部分不参与。
 */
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

/*
 * motor 命令处理入口。
 * 参数：ctx 命令输出上下文；args 形如 "<id> <action> [value]"。
 * 返回：0 成功；参数非法、id 不存在、动作未知或底层调用失败返回 -1。
 * 说明：先解析 argc 与 id 并校验实例存在，再按动作分发：speed 为带符号值，
 *       dir 限定在 MOTOR_STOPPED..MOTOR_BRAKING 区间，stop/info 无附加参数。
 *       value 仅在 argc>=3 时有效，避免越界访问 argv[2]。
 */
static int motor_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[96];
    char *argv[4];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 4);
    uint32_t id;
    const char *action;
    const char *value;
    motor_t *motor;
    int v = 0;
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

    if ((strcasecmp(action, "speed") == 0)) {
        if (value == NULL || !cmd_arg_int(value, &v)) {
            cmd_printf(ctx, "usage: motor <id> speed <n>\n");
            return -1;
        }
        rc = motor_set_speed(motor, (int32_t)v);
    } else if ((strcasecmp(action, "dir") == 0)) {
        if (value == NULL || !cmd_arg_int(value, &v) ||
            v < MOTOR_STOPPED || v > MOTOR_BRAKING) {
            cmd_printf(ctx, "usage: motor <id> dir <0-3>\n");
            return -1;
        }
        rc = motor_set_direction(motor, (motor_direction_e)v);
    } else if ((strcasecmp(action, "stop") == 0)) {
        rc = motor_stop(motor);
    } else if ((strcasecmp(action, "info") == 0)) {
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

/* roshell 命令描述符：绑定名称/帮助/处理函数，其余可选回调置空。 */
static const cmd_t s_motor_def = {
    "motor", "motor control", motor_cmd_handler, NULL, NULL, NULL, NULL
};

/*
 * 向 roshell 注册 motor 命令（幂等）。
 * 参数：无。
 * 返回：无。
 * 说明：借助 s_motor_cmd_ready 保证全局命令表只注册一次；注册结果被忽略，
 *       命令不可用不应影响组件本身运行。
 */
void motor_cmd_register(void)
{
    if (s_motor_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_motor_cmd_ready = true;
    (void)cmd_register(&s_motor_def);
}

/*
 * 登记电机实例，供 motor 命令按 id 访问。
 * 参数：motor 电机对象。
 * 返回：无。
 * 说明：重复登记或表满（MOTOR_CMD_MAX）时静默返回；登记成功后兜底调用
 *       register，避免应用忘记显式注册导致命令缺失。
 */
void motor_cmd_add(motor_t *motor)
{
    if (motor_cmd_index(motor) >= 0 || s_motor_count >= MOTOR_CMD_MAX) {
        return;
    }
    s_motors[s_motor_count++] = motor;
    motor_cmd_register();               /* 兜底：应用未显式注册时仍可用 */
}
