/*
 * params.c - 参数表实现
 *
 * 名称采用固定长度拷贝，超长直接拒绝，避免截断后重名。
 * 序列化使用约 6 位有效数字的十进制文本以兼顾可读性与精度；
 * 反序列化逐行解析。
 */

#include "params.h"
#include "libc/libc.h"
#include "libc/libc.h"

#include <stddef.h>

#include <float.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 在参数表中查找名称；返回下标，未找到返回 -1 */
static int params_find(const param_store_t *store, const char *name)
{
    uint16_t i;

    if (store == NULL || name == NULL) {
        return -1;
    }
    for (i = 0U; i < PARAM_STORE_MAX; i++) {
        if (store->items[i].used &&
            strcmp(store->items[i].name, name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

/* 清零参数表：所有槽位标记为空、count 归零 */
void params_init(param_store_t *store)
{
    if (store == NULL) {
        return;
    }
    memset(store, 0, sizeof(*store));
}

/*
 * 注册一个参数。
 * 约束：名称非空且长度 < PARAM_NAME_MAX（超长直接拒绝，避免截断后重名）、
 *       名称不重复、且 min <= def <= max（用 !(a<=b) 的写法同时拒绝 NaN）。
 * 写入第一个空槽并记录默认值/范围；返回 0 成功，
 * -1 表示参数非法、重名或表已满。
 */
int params_add(param_store_t *store, const char *name,
               float def, float min, float max)
{
    uint16_t i;
    size_t len;

    if (store == NULL || name == NULL || name[0] == '\0') {
        return -1;
    }
    if (!(min <= def) || !(def <= max)) {
        return -1;
    }
    len = strlen(name);
    if (len >= PARAM_NAME_MAX) {
        return -1;
    }
    if (params_find(store, name) >= 0) {
        return -1;
    }

    for (i = 0U; i < PARAM_STORE_MAX; i++) {
        if (!store->items[i].used) {
            memset(&store->items[i], 0, sizeof(store->items[i]));
            memcpy(store->items[i].name, name, len + 1U);
            store->items[i].value = def;
            store->items[i].def = def;
            store->items[i].min = min;
            store->items[i].max = max;
            store->items[i].used = true;
            store->count++;
            return 0;
        }
    }
    return -1;
}

/*
 * 设置参数值：名称必须已注册，且新值必须在 [min, max] 内。
 * 越界返回 -1 且保持原值不变（避免把非法配置写入运行状态）。
 */
int params_set(param_store_t *store, const char *name, float value)
{
    int idx;

    idx = params_find(store, name);
    if (idx < 0) {
        return -1;
    }
    if (value < store->items[idx].min || value > store->items[idx].max) {
        return -1;
    }
    store->items[idx].value = value;
    return 0;
}

/* 读取参数当前值；value 为空、参数不存在或表为空返回 -1 */
int params_get(const param_store_t *store, const char *name, float *value)
{
    int idx;

    if (value == NULL) {
        return -1;
    }
    idx = params_find(store, name);
    if (idx < 0) {
        return -1;
    }
    *value = store->items[idx].value;
    return 0;
}

/* 单个参数恢复默认值；名称不存在返回 -1 */
int params_reset(param_store_t *store, const char *name)
{
    int idx;

    idx = params_find(store, name);
    if (idx < 0) {
        return -1;
    }
    store->items[idx].value = store->items[idx].def;
    return 0;
}

/* 所有已注册参数恢复默认值；未使用的槽位跳过 */
void params_reset_all(param_store_t *store)
{
    uint16_t i;

    if (store == NULL) {
        return;
    }
    for (i = 0U; i < PARAM_STORE_MAX; i++) {
        if (store->items[i].used) {
            store->items[i].value = store->items[i].def;
        }
    }
}

/* 浮点转文本：约 6 位有效数字，去掉尾随 0（不依赖 libc 浮点格式化）
 * 按整数部分大小选择小数位，使整体有效位数约 6 位；
 * 四舍五入后若进位到整数（fp >= 10^decimals）需同步 ip++；
 * NaN/Inf/超大值统一写成 0，避免转 uint32 的未定义行为。 */
static int params_fmt_value(char *buf, uint32_t size, float v)
{
    static const uint32_t pow10[] = { 1U, 10U, 100U, 1000U,
                                      10000U, 100000U, 1000000U };
    bool neg = (v < 0.0f);
    float a = neg ? -v : v;
    uint32_t ip;

    /* 防止 NaN/Inf/超大值转整数（C 标准未定义行为） */
    if (!(a >= 0.0f) || a > 1e9f) {
        a = 0.0f;
        neg = false;
    }
    ip = (uint32_t)a;
    uint32_t decimals;
    uint32_t fp;
    char *dot;
    int n;

    /* 整数部分越大，保留的小数位越少，整体约 6 位有效数字 */
    if (ip >= 100000U) {
        decimals = 0U;
    } else if (ip >= 10000U) {
        decimals = 1U;
    } else if (ip >= 1000U) {
        decimals = 2U;
    } else if (ip >= 100U) {
        decimals = 3U;
    } else if (ip >= 10U) {
        decimals = 4U;
    } else if (ip >= 1U) {
        decimals = 5U;
    } else {
        decimals = 6U;
    }
    fp = (uint32_t)((a - (float)ip) * (float)pow10[decimals] + 0.5f);
    if (fp >= pow10[decimals]) {
        ip++;
        fp = 0U;
    }
    if (decimals == 0U) {
        return snprintf(buf, size, "%s%u", neg ? "-" : "", (unsigned)ip);
    }
    n = snprintf(buf, size, "%s%u.%0*u", neg ? "-" : "", (unsigned)ip,
                   (int)decimals, (unsigned)fp);
    dot = strchr(buf, '.');
    if (dot != NULL) {
        char *end = buf + strlen(buf);

        while (end > dot + 1 && end[-1] == '0') {
            end--;
        }
        if (end == dot + 1) {
            end = dot;                      /* 小数位全为 0：去掉小数点 */
        }
        *end = '\0';
        n = (int)(end - buf);
    }
    return n;
}

/*
 * 序列化为 "name=value\n" 文本，value 使用约 6 位有效数字格式。
 * 需要给结尾 '\0' 留出空间（off < size 时写入）。
 * 返回写入字节数（不含 '\0'）；空间不足/参数非法/格式化失败返回 -1。
 * 中途失败不保证 buf 内容完整，调用方应视为无效输出。
 */
int params_serialize(const param_store_t *store, char *buf, uint32_t size)
{
    uint32_t off = 0U;
    uint16_t i;

    if (store == NULL || buf == NULL || size == 0U) {
        return -1;
    }

    for (i = 0U; i < PARAM_STORE_MAX; i++) {
        int n;
        int remain;
        char val[24];

        if (!store->items[i].used) {
            continue;
        }
        remain = (int)(size - off);
        if (remain <= 1) {
            return -1;
        }
        if (params_fmt_value(val, sizeof(val), store->items[i].value) < 0) {
            return -1;
        }
        n = snprintf(buf + off, (uint32_t)remain, "%s=%s\n",
                       store->items[i].name, val);
        if (n < 0 || n >= remain) {
            return -1;
        }
        off += (uint32_t)n;
    }
    if (off < size) {
        buf[off] = '\0';
    }
    return (int)off;
}

/*
 * 按行解析 "name=value" 文本并应用到已注册参数。
 *
 * 规则：跳过以 '#' 开头的注释行；不含 '=' 的行忽略；
 *       未注册的名称或越界值通过 params_set 失败被静默跳过；
 *       单行最多 63 字符，超长部分被截断（仍按一整行处理）。
 * 返回成功应用的参数个数；一个都没应用或输入为空返回 -1。
 * 只修改已有的参数项，不会因文本内容新增参数。
 */
int params_deserialize(param_store_t *store, const char *text)
{
    char line[64];
    uint32_t li = 0U;
    int applied = 0;
    const char *p;

    if (store == NULL || text == NULL || text[0] == '\0') {
        return -1;
    }

    for (p = text; ; p++) {
        char ch = *p;

        if (ch == '\n' || ch == '\0') {
            if (li > 0U) {
                char *eq;
                line[li] = '\0';
                li = 0U;

                if (line[0] != '#') {
                    eq = strchr(line, '=');
                    if (eq != NULL) {
                        char *end = NULL;
                        float v;

                        *eq = '\0';
                        v = strtof(eq + 1, &end);
                        if (end != eq + 1 && *end == '\0' &&
                            v >= -FLT_MAX && v <= FLT_MAX &&
                            params_set(store, line, v) == 0) {
                            applied++;
                        }
                    }
                }
            }
            if (ch == '\0') {
                break;
            }
            continue;
        }

        if (li < sizeof(line) - 1U) {
            line[li++] = ch;
        }
    }

    return (applied > 0) ? applied : -1;
}
