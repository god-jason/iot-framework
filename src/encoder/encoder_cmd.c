/*
 * encoder_cmd.c - encoder 组件 roshell 命令
 *   encoder <id> read | reset | speed <dt_ms> | info
 *
 * 实例由 encoder_init() 调用 encoder_cmd_add() 登记；首次登记时把命令
 * 注册到 roshell 全局命令表。
 */

#include "encoder_cmd.h"

#include "ros.h"
#include "common.h"
#include "strconv.h"
#include "command.h"

#define ENCODER_CMD_MAX 8U

static encoder_t *s_encoders[ENCODER_CMD_MAX];
static uint8_t s_encoder_count;
static bool s_encoder_cmd_ready;

static int encoder_cmd_index(const encoder_t *enc)
{
    uint8_t i;

    for (i = 0U; i < s_encoder_count; i++) {
        if (s_encoders[i] == enc) {
            return (int)i;
        }
    }
    return -1;
}

static int encoder_cmd_handler(cmd_ctx_t *ctx, const char *args)
{
    char buf[96];
    char *argv[4];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 4);
    uint32_t id;
    const char *action;
    const char *value;
    encoder_t *enc;

    if (argc < 2 || !cmd_arg_uint(argv[0], &id)) {
        cmd_printf(ctx, "usage: encoder <id> read | reset | speed <dt_ms> | info\n");
        return -1;
    }
    if (id >= s_encoder_count || s_encoders[id] == NULL) {
        cmd_printf(ctx, "encoder %u not found\n", (unsigned)id);
        return -1;
    }
    enc = s_encoders[id];
    action = argv[1];
    value = (argc >= 3) ? argv[2] : NULL;

    if (str_icmp(action, "read")) {
        int32_t count = 0;

        if (encoder_read(enc, &count) != 0) {
            cmd_printf(ctx, "encoder[%u] read failed\n", (unsigned)id);
            return -1;
        }
        LOG_INFO("encoder", "encoder[%u] count=%ld", (unsigned)id, (long)count);
        return 0;
    }
    if (str_icmp(action, "reset")) {
        if (encoder_reset(enc) != 0) {
            cmd_printf(ctx, "encoder[%u] reset failed\n", (unsigned)id);
            return -1;
        }
        return 0;
    }
    if (str_icmp(action, "speed")) {
        uint32_t dt_ms = 0U;
        float speed = 0.0f;

        if (value == NULL || !strconv_to_uint(value, &dt_ms) || dt_ms == 0U) {
            cmd_printf(ctx, "usage: encoder <id> speed <dt_ms>\n");
            return -1;
        }
        if (encoder_get_speed(enc, (float)dt_ms / 1000.0f, &speed) != 0) {
            cmd_printf(ctx, "encoder[%u] speed failed\n", (unsigned)id);
            return -1;
        }
        LOG_INFO("encoder", "encoder[%u] speed=%ld pulse/s", (unsigned)id,
              (long)speed);
        return 0;
    }
    if (str_icmp(action, "info")) {
        LOG_INFO("encoder", "encoder[%u] count=%ld speed=%ld pulse/s", (unsigned)id,
              (long)enc->count, (long)enc->speed);
        return 0;
    }

    cmd_printf(ctx, "encoder: unknown action '%s'\n", action);
    return -1;
}

static const cmd_t s_encoder_def = {
    "encoder", "encoder read/reset/speed", encoder_cmd_handler,
    NULL, NULL, NULL, NULL
};

void encoder_cmd_register(void)
{
    if (s_encoder_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_encoder_cmd_ready = true;
    (void)cmd_register(&s_encoder_def);
}

void encoder_cmd_add(encoder_t *enc)
{
    if (encoder_cmd_index(enc) >= 0 || s_encoder_count >= ENCODER_CMD_MAX) {
        return;
    }
    s_encoders[s_encoder_count++] = enc;
    encoder_cmd_register();             /* 兜底：应用未显式注册时仍可用 */
}
