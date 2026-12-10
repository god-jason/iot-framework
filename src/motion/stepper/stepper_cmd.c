/*
 * stepper_cmd.c - stepper 组件 roshell 命令
 *   stepper <id> dir|move|moveto|pos|info [value]
 *
 * 实例由 stepper_init() 调用 stepper_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "stepper_cmd.h"

#include "ros.h"
#include "common.h"
#include "command.h"

#define STEPPER_CMD_MAX 8U

static stepper_t *s_steppers[STEPPER_CMD_MAX];
static uint8_t s_stepper_count;
static bool s_stepper_cmd_ready;

static int stepper_cmd_index(const stepper_t *st)
{
    uint8_t i;

    for (i = 0U; i < s_stepper_count; i++) {
        if (s_steppers[i] == st) {
            return (int)i;
        }
    }
    return -1;
}

static int stepper_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[96];
    char *argv[4];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 4);
    uint32_t id;
    const char *action;
    const char *value;
    stepper_t *st;
    int v = 0;
    int rc;

    if (argc < 2 || !cmd_arg_uint(argv[0], &id)) {
        cmd_printf(ctx, "usage: stepper <id> dir|move|moveto|pos|info [value]\n");
        return -1;
    }
    if (id >= s_stepper_count || s_steppers[id] == NULL) {
        cmd_printf(ctx, "stepper %u not found\n", (unsigned)id);
        return -1;
    }
    st = s_steppers[id];
    action = argv[1];
    value = (argc >= 3) ? argv[2] : NULL;

    if ((strcasecmp(action, "pos") == 0)) {
        int32_t pos = 0;

        (void)stepper_get_position(st, &pos);
        cmd_printf(ctx, "stepper[%u] pos=%ld\n", (unsigned)id, (long)pos);
        return 0;
    }
    if ((strcasecmp(action, "info") == 0)) {
        cmd_printf(ctx, "stepper[%u] pos=%ld dir=%u\n", (unsigned)id,
                   (long)st->position, (unsigned)st->direction);
        return 0;
    }
    if (value == NULL || !cmd_arg_int(value, &v)) {
        cmd_printf(ctx, "usage: stepper <id> dir|move|moveto <value>\n");
        return -1;
    }
    if ((strcasecmp(action, "dir") == 0)) {
        rc = stepper_set_direction(st, (uint8_t)v);
    } else if ((strcasecmp(action, "move") == 0)) {
        rc = stepper_move(st, (int32_t)v);
    } else if ((strcasecmp(action, "moveto") == 0)) {
        rc = stepper_move_to(st, (int32_t)v);
    } else {
        cmd_printf(ctx, "stepper: unknown action '%s'\n", action);
        return -1;
    }

    if (rc != 0) {
        cmd_printf(ctx, "stepper[%u] %s failed\n", (unsigned)id, action);
        return -1;
    }
    return 0;
}

static const cmd_t s_stepper_def = {
    "stepper", "stepper motion control", stepper_cmd_handler,
    NULL, NULL, NULL, NULL
};

void stepper_cmd_register(void)
{
    if (s_stepper_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_stepper_cmd_ready = true;
    (void)cmd_register(&s_stepper_def);
}

void stepper_cmd_add(stepper_t *st)
{
    if (stepper_cmd_index(st) >= 0 || s_stepper_count >= STEPPER_CMD_MAX) {
        return;
    }
    s_steppers[s_stepper_count++] = st;
    stepper_cmd_register();             /* 兜底：应用未显式注册时仍可用 */
}
