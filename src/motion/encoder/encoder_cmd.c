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
#include "command.h"

#define ENCODER_CMD_MAX 8U

static encoder_t *s_encoders[ENCODER_CMD_MAX];
static uint8_t s_encoder_count;
static bool s_encoder_cmd_ready;

/*
 * 按对象指针查找已登记的下标。
 * 参数：enc 编码器对象。
 * 返回：命中返回下标（>=0）；未登记返回 -1。
 * 说明：按指针同一性比较，用于 add 去重与命令按 id 定位实例；
 *       只遍历前 s_encoder_count 项，未初始化部分不参与。
 */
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

/*
 * encoder 命令处理入口。
 * 参数：ctx 命令输出上下文；args 形如 "<id> <action> [value]"。
 * 返回：0 成功；参数非法、id 不存在、动作未知或底层调用失败返回 -1。
 * 说明：先解析 argc 与 id 并校验实例存在，再按动作分发：read 打印计数，
 *       reset 清零，speed 要求 dt_ms>0 并换算为秒，info 打印缓存值。
 *       value 仅在 argc>=3 时有效，避免越界访问 argv[2]。
 */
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

    if ((strcasecmp(action, "read") == 0)) {
        int32_t count = 0;

        if (encoder_read(enc, &count) != 0) {
            cmd_printf(ctx, "encoder[%u] read failed\n", (unsigned)id);
            return -1;
        }
        LOG_INFO("encoder", "encoder[%u] count=%ld", (unsigned)id, (long)count);
        return 0;
    }
    if ((strcasecmp(action, "reset") == 0)) {
        if (encoder_reset(enc) != 0) {
            cmd_printf(ctx, "encoder[%u] reset failed\n", (unsigned)id);
            return -1;
        }
        return 0;
    }
    if ((strcasecmp(action, "speed") == 0)) {
        uint32_t dt_ms = 0U;
        float speed = 0.0f;

        if (value == NULL || !cmd_arg_uint(value, &dt_ms) || dt_ms == 0U) {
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
    if ((strcasecmp(action, "info") == 0)) {
        LOG_INFO("encoder", "encoder[%u] count=%ld speed=%ld pulse/s", (unsigned)id,
              (long)enc->count, (long)enc->speed);
        return 0;
    }

    cmd_printf(ctx, "encoder: unknown action '%s'\n", action);
    return -1;
}

/* roshell 命令描述符：绑定名称/帮助/处理函数，其余可选回调置空。 */
static const cmd_t s_encoder_def = {
    "encoder", "encoder read/reset/speed", encoder_cmd_handler,
    NULL, NULL, NULL, NULL
};

/*
 * 向 roshell 注册 encoder 命令（幂等）。
 * 参数：无。
 * 返回：无。
 * 说明：借助 s_encoder_cmd_ready 保证全局命令表只注册一次；注册结果被忽略，
 *       命令不可用不应影响组件本身运行。
 */
void encoder_cmd_register(void)
{
    if (s_encoder_cmd_ready) {
        return;                         /* 幂等：重复调用只注册一次 */
    }
    s_encoder_cmd_ready = true;
    (void)cmd_register(&s_encoder_def);
}

/*
 * 登记编码器实例，供 encoder 命令按 id 访问。
 * 参数：enc 编码器对象。
 * 返回：无。
 * 说明：重复登记或表满（ENCODER_CMD_MAX）时静默返回；登记成功后兜底调用
 *       register，避免应用忘记显式注册导致命令缺失。
 */
void encoder_cmd_add(encoder_t *enc)
{
    if (encoder_cmd_index(enc) >= 0 || s_encoder_count >= ENCODER_CMD_MAX) {
        return;
    }
    s_encoders[s_encoder_count++] = enc;
    encoder_cmd_register();             /* 兜底：应用未显式注册时仍可用 */
}
