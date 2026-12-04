/*
 * config_cmd.c - 配置管理 Shell 命令（JSON 方式）
 *
 * 依赖 config.h 的注册表与按键读写接口：
 *   cfg [list]               列出注册项
 *   cfg get <name>           KV 记录 -> JSON（无记录时输出默认值）
 *   cfg set <name> <json>    JSON -> 结构体（缺失字段默认）并保存
 *   cfg del <name>           删除记录
 *
 * JSON 文本建议紧凑（无空格）；如带空格，可用双引号包裹整段文本。
 */

#include "config_cmd.h"

#include "config.h"
#include "ros.h"
#include "ros_mem.h"
#include "command.h"
#include "string_stream.h"
#include "strings.h"
#include "var_json.h"

#include <string.h>

/* 命令行文本缓冲 */
#define CFG_CMD_TEXTMAX  160U

/* 还原 JSON 文本里的 \" 转义（外层引号已由 cmd_args_split 去掉） */
static void cfg_unquote(const char *in, char *out, uint32_t cap)
{
    uint32_t n = 0U;

    if (in == NULL || cap == 0U) {
        return;
    }
    while (*in != '\0' && (n + 1U) < cap) {
        if (in[0] == '\\' && in[1] == '"') {
            out[n++] = '"';
            in += 2;
            continue;
        }
        out[n++] = *in++;
    }
    out[n] = '\0';
}

/* 打印已注册配置项及其记录状态 */
static int cfg_list(cmd_ctx_t *ctx)
{
    uint32_t i;
    uint32_t n = config_item_count();

    if (n == 0U) {
        cmd_printf(ctx, "cfg: no registered config\n");
        return 0;
    }
    cmd_printf(ctx, "NAME                 KEY                  SIZE  STATE\n");
    for (i = 0U; i < n; i++) {
        const config_item_t *item = config_item_at(i);
        const char *state = "io!";
        void *buf;

        buf = ros_mem_malloc(item->size);
        if (buf != NULL) {
            int rc;

            memset(buf, 0, item->size);
            rc = config_load(item->id, buf, item->size);

            if (rc == CONFIG_OK) {
                state = "saved";
            } else if (rc == CONFIG_NONE) {
                state = "default";
            } else if (rc == CONFIG_ERR_SIZE) {
                state = "size!";
            }
            ros_mem_free(buf);
        }
        cmd_printf(ctx, "%-20s %-20s %5u  %s\n", item->name,
                   item->id, (unsigned)item->size, state);
    }
    return 0;
}

/* 结构体 -> JSON 文本（ros_mem 分配，调用方 var_free_json 释放） */
static char *cfg_to_json(const config_item_t *item, const void *data)
{
    uint32_t cap = (uint32_t)item->size * 4U + 64U;
    char *buf = (char *)ros_mem_malloc(cap);
    string_stream_t ss;

    if (buf == NULL) {
        return NULL;
    }
    if (string_stream_open_write(&ss, buf, cap) != 0) {
        ros_mem_free(buf);
        return NULL;
    }
    if (item->to_json_stream(data, (stream_t *)&ss) != ST_OK) {
        ros_mem_free(buf);
        return NULL;
    }
    return buf;
}

/* 读取配置并输出 JSON；无记录/长度不符时输出默认值 */
static int cfg_get(cmd_ctx_t *ctx, const config_item_t *item)
{
    void *data = ros_mem_malloc(item->size);
    char *json;

    if (data == NULL) {
        cmd_printf(ctx, "cfg: no memory\n");
        return -1;
    }
    memset(data, 0, item->size);
    if (config_load(item->id, data, item->size) != CONFIG_OK) {
        string_stream_t in;

        if (string_stream_open_read(&in, "{}", 2U) == 0) {
            (void)item->from_json_stream(data, (stream_t *)&in);
        }
    }
    json = cfg_to_json(item, data);
    ros_mem_free(data);
    if (json == NULL) {
        cmd_printf(ctx, "cfg: to json failed\n");
        return -1;
    }
    cmd_printf(ctx, "%s = %s\n", item->name, json);
    var_free_json(json);
    return 0;
}

/* JSON -> 结构体 -> KV；缺失字段用默认值 */
static int cfg_set(cmd_ctx_t *ctx, const config_item_t *item, const char *text)
{
    void *data = ros_mem_malloc(item->size);
    string_stream_t in;
    int rc;
    char *json;

    if (data == NULL) {
        cmd_printf(ctx, "cfg: no memory\n");
        return -1;
    }
    memset(data, 0, item->size);
    if (text == NULL ||
        string_stream_open_read(&in, text, (uint32_t)strlen(text)) != 0 ||
        !item->from_json_stream(data, (stream_t *)&in)) {
        cmd_printf(ctx, "cfg: %s: invalid json\n", item->name);
        ros_mem_free(data);
        return -1;
    }
    rc = config_save(item->id, data, item->size);
    if (rc != CONFIG_OK) {
        cmd_printf(ctx, "cfg: %s: save failed (%d)\n", item->name, rc);
        ros_mem_free(data);
        return -1;
    }
    json = cfg_to_json(item, data);
    ros_mem_free(data);
    if (json != NULL) {
        cmd_printf(ctx, "cfg: %s saved = %s\n", item->name, json);
        var_free_json(json);
    } else {
        cmd_printf(ctx, "cfg: %s saved\n", item->name);
    }
    return 0;
}

static int cfg_del(cmd_ctx_t *ctx, const config_item_t *item)
{
    int rc = config_delete(item->id);

    if (rc != CONFIG_OK) {
        cmd_printf(ctx, "cfg: %s: delete failed (%d)\n", item->name, rc);
        return -1;
    }
    cmd_printf(ctx, "cfg: %s deleted\n", item->name);
    return 0;
}

static int cmd_cfg(cmd_ctx_t *ctx, const char *args)
{
    char buf[CFG_CMD_TEXTMAX + 64U];
    char *argv[4];
    int argc = cmd_args_split(args, buf, sizeof(buf), argv, 4);
    const char *action;
    const char *name;
    const char *text;
    const config_item_t *item;
    char jbuf[CFG_CMD_TEXTMAX];

    action = (argc >= 1) ? argv[0] : NULL;
    if (action == NULL || action[0] == '\0' || str_icmp(action, "list")) {
        return cfg_list(ctx);
    }

    name = (argc >= 2) ? argv[1] : NULL;
    if (name == NULL || name[0] == '\0') {
        cmd_printf(ctx, "cfg: missing config name\n");
        return -1;
    }
    item = config_find(name);
    if (item == NULL) {
        cmd_printf(ctx, "cfg: '%s' not registered\n", name);
        return -1;
    }

    if (str_icmp(action, "get")) {
        return cfg_get(ctx, item);
    }
    if (str_icmp(action, "del")) {
        return cfg_del(ctx, item);
    }
    if (str_icmp(action, "set")) {
        text = (argc >= 3) ? argv[2] : NULL;
        if (text == NULL || text[0] == '\0') {
            cmd_printf(ctx, "cfg: missing json text\n");
            return -1;
        }
        cfg_unquote(text, jbuf, sizeof(jbuf));
        return cfg_set(ctx, item, jbuf);
    }

    cmd_printf(ctx, "cfg: unknown action '%s'\n", action);
    return -1;
}

static const cmd_t s_cfg_def = {
    "cfg", "config json: list/get/set/del", cmd_cfg, NULL, NULL, NULL, NULL
};

int config_cmd_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    if (cmd_register(&s_cfg_def) != 0) {
        return -1;
    }
    ready = true;
    return 0;
}
