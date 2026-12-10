/*
 * var_json.c - var_t 与 JSON 文本互转（基于 src/codec/json 的 json_in / json_out）
 *
 * 序列化：递归调用 json_out_* 流式写出，ARRAY/OBJECT 深度受限；
 * 反序列化：json_in 回调构建 var_t，字符串写入调用方缓冲。
 *
 * 内存：
 *   - var_to_json 返回 ros_mem 分配文本，需 var_free_json 释放；
 *   - var_from_json_ex 的容器由 ros_mem 分配，归属 *out，用 var_free 释放；
 *     字符串顺序写入 strbuf（scalar 模式写到起始位置并截断）。
 */

#include "var_json.h"
#include "common.h"
#include "json_in.h"
#include "json_num.h"
#include "json_out.h"

#include "libc/mem.h"
#include "string_stream.h"
#include "libc/libc.h"
#include "libc/libc.h"

#include <float.h>
#include <string.h>

/*
 * 解析/序列化允许的最大容器嵌套深度：默认复用 json_out 的上限。
 * 递归写出与回调建树都受它约束，超出即失败，避免畸形输入耗尽栈空间。
 */
#ifndef VAR_JSON_MAX_DEPTH
#define VAR_JSON_MAX_DEPTH JSON_OUT_MAX_DEPTH
#endif

static bool array_write(const vec_t *arr, json_out_t *o, uint32_t depth);
static bool var_json_write(const var_t *v, json_out_t *o, uint32_t depth);

/* ============================== var -> JSON ============================== */

/*
 * 序列化 VAR_ARRAY 为 JSON 数组 "[e0,e1,...]"。
 * arr、o 由调用方保证非 NULL；depth 为本层容器深度，用于递归上限判断。
 * 只接受元素类型为 var_t 的 vec（elem_size 必须等于 sizeof(var_t)），
 * 否则说明外部 vec 布局不符，直接失败而不是按错误步长读取内存。
 * 无内存分配；失败时可能已写出部分 JSON，由上层丢弃整次输出。
 */
static bool array_write(const vec_t *arr, json_out_t *o, uint32_t depth)
{
    uint32_t i;

    if (arr->elem_size != sizeof(var_t)) {
        return false;
    }
    if (json_out_array_begin(o) != JSON_OUT_OK) {
        return false;
    }
    for (i = 0U; i < arr->len; i++) {
        const var_t *elem = (const var_t *)vec_at(arr, i);

        if (!var_json_write(elem, o, depth + 1U)) {
            return false;
        }
    }
    return json_out_array_end(o) == JSON_OUT_OK;
}

/*
 * 序列化 VAR_OBJECT 为 JSON 对象 "{\"k\":v,...}"。
 * 依赖 map 的 value 为 var_t*；value 为 NULL 时输出 null（防御性处理）。
 * 遍历顺序由 map_iter 决定（按键升序），无内存分配。
 * depth 语义同 array_write：成员值再深一层。
 */
static bool object_write(const map_t *obj, json_out_t *o, uint32_t depth)
{
    map_iter_t it;
    map_item_t item;

    if (json_out_object_begin(o) != JSON_OUT_OK) {
        return false;
    }
    map_iter_begin(obj, &it);
    while (map_iter_next(&it, &item)) {
        if (json_out_put_key(o, item.key) != JSON_OUT_OK) {
            return false;
        }
        if (item.value != NULL) {
            if (!var_json_write((const var_t *)item.value, o, depth + 1U)) {
                return false;
            }
        } else if (json_out_put_null(o) != JSON_OUT_OK) {
            return false;
        }
    }
    return json_out_object_end(o) == JSON_OUT_OK;
}

/*
 * 单值递归分派：按 v->type 选择对应的 json_out 接口写出。
 * depth 从 0 开始，容器每嵌套一层加一；超过 VAR_JSON_MAX_DEPTH 立即失败，
 * 防止畸形或循环结构导致递归栈溢出。
 * 边界处理：STRING 的 NULL 指针按 "" 输出；ARRAY/OBJECT 的 NULL 指针按
 * null 输出（与 var_free 允许 NULL 容器的约定一致）；未知 type 视为失败。
 * 浮点的 NaN/Inf/超大值由 json_out_put_number 统一转成 null。
 * 不分配内存，也不修改 v；深度与流状态由 o 维护。
 */
static bool var_json_write(const var_t *v, json_out_t *o, uint32_t depth)
{
    if (v == NULL || depth > VAR_JSON_MAX_DEPTH) {
        return false;
    }

    switch (v->type) {
    case VAR_NONE:
        return json_out_put_null(o) == JSON_OUT_OK;
    case VAR_BOOL:
        return json_out_put_boolean(o, v->value.b) == JSON_OUT_OK;
    case VAR_INT8:
        return json_out_put_int(o, v->value.i8) == JSON_OUT_OK;
    case VAR_UINT8:
        return json_out_put_uint(o, v->value.u8) == JSON_OUT_OK;
    case VAR_INT16:
        return json_out_put_int(o, v->value.i16) == JSON_OUT_OK;
    case VAR_UINT16:
        return json_out_put_uint(o, v->value.u16) == JSON_OUT_OK;
    case VAR_INT32:
        return json_out_put_int(o, v->value.i32) == JSON_OUT_OK;
    case VAR_UINT32:
        return json_out_put_uint(o, v->value.u32) == JSON_OUT_OK;
    case VAR_INT64:
        return json_out_put_int(o, v->value.i64) == JSON_OUT_OK;
    case VAR_UINT64:
        return json_out_put_uint(o, v->value.u64) == JSON_OUT_OK;
    case VAR_FLOAT32:
        return json_out_put_number(o, (double)v->value.f32) == JSON_OUT_OK;
    case VAR_FLOAT64:
        return json_out_put_number(o, v->value.f64) == JSON_OUT_OK;
    case VAR_STRING:
        return json_out_put_string(o, (v->value.s != NULL) ? v->value.s : "") == JSON_OUT_OK;
    case VAR_ARRAY:
        return (v->value.arr != NULL)
                   ? array_write(v->value.arr, o, depth + 1U)
                   : json_out_put_null(o) == JSON_OUT_OK;
    case VAR_OBJECT:
        return (v->value.obj != NULL)
                   ? object_write(v->value.obj, o, depth + 1U)
                   : json_out_put_null(o) == JSON_OUT_OK;
    default:
        return false;
    }
}

/*
 * 把 var 树序列化为紧凑 JSON 文本（ros_mem 分配，调用方用 var_free_json 释放）。
 * 采用两遍写出：第一遍用 json_count_write 计数得到精确字节数，第二遍按
 * need+1 分配后真正写入，避免边写边扩容。
 * 返回文本指针；v 为 NULL、深度超限、内存不足、need+1 会回绕或任一遍写失败
 * 时返回 NULL，且已分配的文本会在此函数内释放。
 * 不修改 v；返回文本与 v 均无锁保护，跨任务共享同一 var 树时需调用方加锁。
 */
char *var_to_json(const var_t *v)
{
    stream_t io;
    json_out_t o;
    string_stream_t ss;
    uint32_t need = 0U;
    char *text;

    if (v == NULL) {
        return NULL;
    }
    /* 第一遍：只统计字节数 */
    io.read = NULL;
    io.write = json_count_write;
    io.close = NULL;
    io.user = &need;
    if (json_out_init(&o, &io) != JSON_OUT_OK) {
        return NULL;
    }
    if (!var_json_write(v, &o, 0U) ||
        json_out_deinit(&o) != JSON_OUT_OK) {
        return NULL;
    }

    /* 第二遍：按精确容量写入 */
    if (need == UINT32_MAX) {
        return NULL;                    /* need + 1 会回绕 */
    }
    text = (char *)malloc(need + 1U);
    if (text == NULL) {
        return NULL;
    }
    if (string_stream_open_write(&ss, text, need + 1U) != 0 ||
        json_out_init(&o, (stream_t *)&ss) != JSON_OUT_OK ||
        !var_json_write(v, &o, 0U) ||
        json_out_deinit(&o) != JSON_OUT_OK) {
        free(text);
        return NULL;
    }
    return text;
}

/*
 * 释放 var_to_json 返回的文本。
 * NULL 安全；只接受本模块用 ros_mem 分配的指针，重复释放或传入栈/常量
 * 指针属于未定义行为（本函数不做记录）。
 */
void var_free_json(char *text)
{
    if (text != NULL) {
        free(text);
    }
}

/* ============================== 反序列化 ============================== */

#ifndef VJ_STR_MAX
#define VJ_STR_MAX   256U   /* json_in 字符串解码缓冲 */
#endif
#ifndef VJ_KEY_MAX
#define VJ_KEY_MAX   64U    /* 对象键缓冲 */
#endif

/*
 * 反序列化上下文：用固定深度的栈式结构构建 var 树。
 *   - stack[depth] 保存已创建但尚未挂到父容器上的容器（ros_mem 分配）；
 *   - keys/has_key 为每个对象层记录“刚解析的键”，值回调到达时配对；
 *   - strbuf/strcap/used：ex 模式顺序追加字符串；scalar 模式复用起始位置；
 *   - ex/containers：区分 var_from_json（仅标量）与 var_from_json_ex（完整）；
 *   - root_set 保证顶层只接受一个值；err 一旦置位所有回调立即短路。
 * 该结构只在一次解析内使用，非线程安全，也不能跨解析复用（需先 memset）。
 */
typedef struct {
    var_t   *out;
    char    *strbuf;
    uint32_t strcap;
    uint32_t used;          /* ex 模式：strbuf 已用字节 */
    bool     ex;            /* 完整解析语义（容器 + 整数降级） */
    bool     containers;    /* 是否允许 {} / [] */
    var_t    stack[VAR_JSON_MAX_DEPTH];
    uint32_t depth;
    char     keys[VAR_JSON_MAX_DEPTH][VJ_KEY_MAX];
    bool     has_key[VAR_JSON_MAX_DEPTH];
    bool     root_set;
    bool     err;
} vj_ctx_t;

/*
 * 把一个已构造好的值挂到当前树。
 * depth==0 表示顶层：直接覆盖 *out 并转移所有权（随后 var_init(val)）。
 * 非顶层：对象要求本层已有键，数组直接追加；两者都用 take 转移所有权，
 * 避免对整棵子树做深拷贝。
 * 失败时不转移，val 仍归调用方（vj_close 负责释放）；成功返回 true。
 */
static bool vj_attach(vj_ctx_t *c, var_t *val)
{
    var_t *parent;

    if (c->depth == 0U) {
        if (c->root_set) {
            return false;
        }
        *c->out = *val;
        var_init(val);                  /* 所有权转移到根 */
        c->root_set = true;
        return true;
    }
    parent = &c->stack[c->depth - 1U];
    if (parent->type == VAR_OBJECT) {
        uint32_t pi = c->depth - 1U;

        if (!c->has_key[pi]) {
            return false;
        }
        /* 转移所有权，避免每层关闭时对整个子树深拷贝 */
        if (!var_object_take(parent, c->keys[pi], val)) {
            return false;
        }
        c->has_key[pi] = false;
        return true;
    }
    if (parent->type == VAR_ARRAY) {
        return var_array_take(parent, val);
    }
    return false;
}

/*
 * json_in 回调：遇到 '{'。
 * 标量模式（containers=false）下容器一律报错；depth 达到上限同样失败，
 * 与写出侧保持同一深度约定。
 * 新对象由 ros_mem 分配并压栈，所有权暂归上下文，最终由 vj_close 转移。
 * has_key 清零，避免上一层残留的键被误用。
 */
static bool vj_on_object(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (c->err) {
        return false;
    }
    if (!c->containers || c->depth >= VAR_JSON_MAX_DEPTH) {
        c->err = true;
        return false;
    }
    if (var_object_new(&c->stack[c->depth]) == NULL) {
        c->err = true;
        return false;
    }
    c->has_key[c->depth] = false;
    c->depth++;
    return true;
}

/*
 * json_in 回调：遇到 '['；语义与 vj_on_object 完全对称，只是容器类型不同。
 */
static bool vj_on_array(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (c->err) {
        return false;
    }
    if (!c->containers || c->depth >= VAR_JSON_MAX_DEPTH) {
        c->err = true;
        return false;
    }
    if (var_array_new(&c->stack[c->depth]) == NULL) {
        c->err = true;
        return false;
    }
    c->has_key[c->depth] = false;
    c->depth++;
    return true;
}

/*
 * json_in 回调：对象成员键。
 * 键复制到当前层的固定槽位，回调返回后不依赖 json_in 的内部缓冲；
 * 键暂存后由随后的值回调消费，父容器类型在 vj_attach 阶段再校验。
 * 键长度必须 < VJ_KEY_MAX：静默截断会让不同键映射到同一槽位，这里直接失败。
 * 不在对象层或 key 为 NULL 视为解析错误。
 */
static bool vj_on_member(void *p, const char *key)
{
    vj_ctx_t *c = (vj_ctx_t *)p;

    if (c->err) {
        return false;
    }
    if (c->depth == 0U || c->depth > VAR_JSON_MAX_DEPTH || key == NULL) {
        c->err = true;
        return false;
    }
    /* 键超长必须报错：静默截断会让不同键映射到同一槽位 */
    if (strlen(key) >= VJ_KEY_MAX) {
        c->err = true;
        return false;
    }
    libc_copy(c->keys[c->depth - 1U], VJ_KEY_MAX, key);
    c->has_key[c->depth - 1U] = true;
    return true;
}

/*
 * 关闭当前容器：出栈并挂接到父容器（depth 为 0 时作为根）。
 * 成功时所有权已转移（根赋值或 take），本地不再释放；
 * 失败时 val 仍归本地，必须释放以免泄漏。出栈后清空槽位与 has_key，
 * 防止后续事件误用残留数据。
 */
static bool vj_close(vj_ctx_t *c)
{
    var_t val;

    if (c->err) {
        return false;
    }
    if (c->depth == 0U) {
        c->err = true;
        return false;
    }
    c->depth--;
    val = c->stack[c->depth];
    memset(&c->stack[c->depth], 0, sizeof(var_t));
    c->has_key[c->depth] = false;

    if (!vj_attach(c, &val)) {
        c->err = true;
        var_free(&val);                 /* 失败时所有权仍在本地 */
    }
    /* 成功：vj_attach 已转移所有权（take/根赋值），不再释放 */
    return !c->err;
}

/* json_in 回调：遇到 '}'，与 vj_on_object 的出栈挂接逻辑共用 vj_close。 */
static bool vj_on_object_end(void *p)
{
    return vj_close((vj_ctx_t *)p);
}

/* json_in 回调：遇到 ']'，与 vj_on_array 的出栈挂接逻辑共用 vj_close。 */
static bool vj_on_array_end(void *p)
{
    return vj_close((vj_ctx_t *)p);
}

/*
 * json_in 回调：字符串值。
 * 两种内存模式：
 *   - ex 模式：在 strbuf 尾部追加一份 NUL 结尾副本，空间不足直接失败
 *     （不做截断，避免产生被悄悄改写的值）；随后 used 指向下一空位。
 *   - scalar 模式：复制到 strbuf 起始处，按 strcap 截断到 strcap-1 字节。
 * 字符串所有权仍属调用方 strbuf，var 只借用；strbuf 生命周期必须覆盖 var。
 * strbuf 为 NULL 或容量不足时按参数错误处理。
 */
static bool vj_on_string(void *p, const char *str)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;
    const char *ptr;
    size_t n;

    if (c->err) {
        return false;
    }
    if (str == NULL) {
        c->err = true;
        return false;
    }
    n = strlen(str);
    if (c->ex) {
        if (c->strbuf == NULL ||
            c->used + (uint32_t)n + 1U > c->strcap) {
            c->err = true;
            return false;
        }
        memcpy(&c->strbuf[c->used], str, n + 1U);
        ptr = &c->strbuf[c->used];
        c->used += (uint32_t)n + 1U;
    } else {
        if (c->strbuf == NULL || c->strcap == 0U) {
            c->err = true;
            return false;
        }
        libc_copy(c->strbuf, c->strcap, str);   /* 截断 */
        ptr = c->strbuf;
    }
    var_set_string(&v, ptr);
    if (!vj_attach(c, &v)) {
        c->err = true;
    }
    return !c->err;
}

/* 数字文本 -> var：scalar 模式 int32 -> float32；ex 模式 int32 -> int64 -> uint64 -> float32 */
/*
 * 数字原文到 var 的类型降级。
 * 整数部分统一由 json_parse_int64 解析（与 struct_json 的物模型数值规则一致：
 * 允许首尾空白、H/I/C/D 前缀与 0x 十六进制），再按宽度选择 int32/int64/uint64；
 * 整数无法表示时回落 strtof（小数/指数）。转换全部失败返回 false 且不写 v。
 */
static bool vj_set_number(vj_ctx_t *c, const char *raw, var_t *v)
{
    bool neg;
    uint64_t mag;
    char *end = NULL;
    float f;

    if (raw == NULL) {
        return false;
    }
    if (json_parse_int64(raw, &neg, &mag)) {
        if (neg) {
            if (mag <= (uint64_t)INT32_MAX + 1U) {
                var_set_int32(v, (mag == (uint64_t)INT32_MAX + 1U)
                                 ? INT32_MIN : -(int32_t)mag);
                return true;
            }
            if (c->ex && mag <= (uint64_t)INT64_MAX + 1U) {
                var_set_int64(v, (mag == (uint64_t)INT64_MAX + 1U)
                                 ? INT64_MIN : -(int64_t)mag);
                return true;
            }
        } else {
            if (mag <= (uint64_t)INT32_MAX) {
                var_set_int32(v, (int32_t)mag);
                return true;
            }
            if (c->ex) {
                if (mag <= (uint64_t)INT64_MAX) {
                    var_set_int64(v, (int64_t)mag);
                } else {
                    var_set_uint64(v, mag);
                }
                return true;
            }
        }
    }
    f = strtof(raw, &end);
    if (end == raw || *end != '\0' || !(f >= -FLT_MAX && f <= FLT_MAX)) {
        return false;
    }
    var_set_float32(v, f);
    return true;
}

/*
 * json_in 回调：数字。
 * 不使用回调给出的 double（大整数会丢精度），而是按 raw 原文重新转换，
 * 以尽量保留整数类型与边界值。转换失败或挂接失败均置 err。
 */
static bool vj_on_number(void *p, const char *raw, double value)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    (void)value;
    if (c->err || raw == NULL) {
        c->err = true;
        return false;
    }
    if (!vj_set_number(c, raw, &v)) {
        c->err = true;
        return false;
    }
    if (!vj_attach(c, &v)) {
        c->err = true;
        return false;
    }
    return true;
}

/* json_in 回调：true/false；构造布尔标量后挂接，失败即置 err。 */
static bool vj_on_boolean(void *p, bool value)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    if (c->err) {
        return false;
    }
    var_set_bool(&v, value);
    if (!vj_attach(c, &v)) {
        c->err = true;
        return false;
    }
    return true;
}

/* json_in 回调：null；构造 VAR_NONE 后挂接，失败即置 err。 */
static bool vj_on_null(void *p)
{
    vj_ctx_t *c = (vj_ctx_t *)p;
    var_t v;

    if (c->err) {
        return false;
    }
    var_init(&v);
    if (!vj_attach(c, &v)) {
        c->err = true;
        return false;
    }
    return true;
}

/*
 * 回调表：on_item 留空（数组元素不需要下标），其余事件交给 vj_* 处理。
 * 顺序必须与 json_in_cb_t 字段一一对应，增删字段时要同步修改本表。
 */
static const json_in_cb_t s_vj_cb = {
    vj_on_object, vj_on_object_end, vj_on_array, vj_on_array_end,
    vj_on_member, NULL, vj_on_string, vj_on_number, vj_on_boolean, vj_on_null
};

/*
 * 反序列化核心：从任意 stream_t 解析一个完整 JSON 值。
 * allow_containers/ex_numbers 决定标量模式还是完整模式；strbuf 归调用方所有。
 * 使用 STREAM_NO_WAIT 单次拉取：不阻塞等待，数据不足时 json_in 返回 MORE，
 * 此时按解析失败处理（本接口不实现跨调用续解析）。
 * 成功时才把 tmp 移到 *out；失败时从栈顶释放尚未挂接的容器并释放根 tmp，
 * 保证不泄漏且 *out 保持原值。decode 为栈上临时字符串解码缓冲。
 * 无锁；同一 strbuf/上下文不能并发使用。
 */
static bool var_json_parse_stream(stream_t *in, var_t *out, char *strbuf,
                                  uint32_t strcap, bool allow_containers,
                                  bool ex_numbers)
{
    vj_ctx_t c;
    json_in_t ji;
    var_t tmp;
    int st;
    char decode[VJ_STR_MAX];

    if (in == NULL || out == NULL) {
        return false;
    }
    memset(&c, 0, sizeof(c));
    var_init(&tmp);
    c.out = &tmp;
    c.strbuf = strbuf;
    c.strcap = strcap;
    c.ex = ex_numbers;
    c.containers = allow_containers;

    if (json_in_init(&ji, in, &s_vj_cb, &c, decode, sizeof(decode)) !=
        JSON_IN_OK) {
        return false;
    }
    st = json_in_read(&ji, STREAM_NO_WAIT);

    if (c.err || st != JSON_IN_DONE) {
        while (c.depth > 0U) {
            c.depth--;
            var_free(&c.stack[c.depth]);
        }
        var_free(&tmp);
        return false;
    }
    *out = tmp;
    return true;
}

/* ============================== 文本入口 ============================== */

/* 剩余部分是否全为 JSON 空白 */
/*
 * 检查流中剩余字节是否全为 JSON 空白（空格/\t/\r/\n）。
 * 用于拒绝“一个输入里包含多个值”的情况；只读 ss 的缓冲与游标，不改变状态。
 */
static bool vj_text_rest_blank(const string_stream_t *ss)
{
    uint32_t i;

    for (i = ss->pos; i < ss->len; i++) {
        char c = ss->buf[i];

        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') {
            return false;
        }
    }
    return true;
}

/*
 * 标量入口：解析 null/bool/number/string。
 * 数字只按 int32 -> float32 处理；字符串复制进 strbuf（截断），因此
 * strbuf 为 NULL 时只接受非字符串值。解析后要求剩余内容仅为空白。
 * 失败时返回 false 且 *out 不被修改；成功时字符串指针指向 strbuf，调用方
 * 必须保证 strbuf 的生命周期覆盖 var 的使用。
 */
bool var_from_json(const char *text, var_t *out, char *strbuf, uint32_t strcap)
{
    string_stream_t ss;
    var_t tmp;

    if (text == NULL || out == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, text, (uint32_t)strlen(text)) != 0) {
        return false;
    }
    if (!var_json_parse_stream((stream_t *)&ss, &tmp, strbuf, strcap,
                               false, false)) {
        return false;
    }
    if (!vj_text_rest_blank(&ss)) {
        var_free(&tmp);
        return false;                   /* 只允许一个 JSON 值 */
    }
    *out = tmp;
    return true;
}

/*
 * 完整入口：在标量解析基础上支持对象/数组与更宽的整数降级。
 * 容器由 ros_mem 分配，成功时所有权归 *out，调用方用 var_free 释放；
 * 字符串（含对象键）顺序写入 strbuf，空间不足即失败，不做静默截断，
 * 因此 strbuf 必须足够大且生命周期覆盖 var。
 * 同样要求整个输入只有一个 JSON 值（尾部只允许空白）。
 */
bool var_from_json_ex(const char *text, var_t *out, char *strbuf,
                      uint32_t strcap)
{
    string_stream_t ss;
    var_t tmp;

    if (text == NULL || out == NULL) {
        return false;
    }
    if (string_stream_open_read(&ss, text, (uint32_t)strlen(text)) != 0) {
        return false;
    }
    if (!var_json_parse_stream((stream_t *)&ss, &tmp, strbuf, strcap,
                               true, true)) {
        return false;
    }
    if (!vj_text_rest_blank(&ss)) {
        var_free(&tmp);
        return false;
    }
    *out = tmp;
    return true;
}

/* ============================== 流式接口 ============================== */

/* 计数并转发写入 */
/*
 * 计数转发流上下文：dst 为下游流，written 记录实际写出的字节数。
 * 仅在一次 var_to_json_stream 调用期间有效，栈上分配。
 */
typedef struct {
    stream_t *dst;
    uint32_t  written;
} vjs_count_t;

/*
 * stream 写回调适配器：把数据转发给 dst 并累计实际写出的字节数。
 * 返回值原样透传（可能小于 n 表示部分写，<0 表示失败）；
 * 失败时不累计，json_out 会把负值转换为 IO 错误。
 */
static int vjs_count_write(stream_t *s, const void *p, uint32_t n)
{
    vjs_count_t *c = (vjs_count_t *)s->user;
    int r = stream_write(c->dst, p, n);

    if (r < 0) {
        return -1;
    }
    c->written += (uint32_t)r;
    return r;
}

/*
 * 流式序列化：不构造完整文本，递归遍历 v 并直接写入 out。
 * 返回累计写出的字节数；out 为 NULL、v 非法、深度超限或任一段写失败返回 -1。
 * 不分配堆内存（仅栈上上下文）；out 的缓冲区由调用方提供并负责释放。
 * 写回调可以是阻塞的，调用期间不要在其他任务并发修改同一 var 树。
 */
int var_to_json_stream(const var_t *v, stream_t *out)
{
    json_out_t o;
    stream_t io;
    vjs_count_t c;
    bool ok;

    if (out == NULL) {
        return -1;
    }
    c.dst = out;
    c.written = 0U;
    io.read = NULL;
    io.write = vjs_count_write;
    io.close = NULL;
    io.user = &c;

    if (json_out_init(&o, &io) != JSON_OUT_OK) {
        return -1;
    }
    ok = var_json_write(v, &o, 0U) &&
         json_out_deinit(&o) == JSON_OUT_OK;
    return ok ? (int)c.written : -1;
}

/*
 * 流式完整入口：支持对象/数组，字符串写入调用方 strbuf。
 * 只解析流中的“一个” JSON 值，不检查其后是否还有多余内容（与文本入口不同，
 * 便于在同一连接上继续读取后续报文）。
 * 是否阻塞取决于 in->read 的 timeout 语义；失败时 *out 保持原值且容器释放。
 */
bool var_from_json_stream(stream_t *in, var_t *out, char *strbuf,
                          uint32_t strcap)
{
    return var_json_parse_stream(in, out, strbuf, strcap, true, true);
}
