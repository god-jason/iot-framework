/*
 * json_in.c - JSON 流式反序列化（stream_t）
 *
 * 逐字节读取的递归下降状态机；不阻塞（timeout 透传 stream_read），
 * 通过回调上报对象/数组/成员/元素与标量值。
 */

#include "json_in.h"
#include "libc/libc.h"

#include <errno.h>
#include <string.h>
/* ============================== 输入 ============================== */

enum {
    IN_S_ROOT = 0U,        /* 顶层值之前 */
    IN_S_VALUE,            /* 需要一个值（数组元素 / 对象成员值） */
    IN_S_OBJ_KEY,          /* 对象中：键或 '}' */
    IN_S_OBJ_KEY_STRICT,   /* 逗号之后：必须是键 */
    IN_S_COLON,            /* 键之后：':' */
    IN_S_AFTER,            /* 值之后：',' 或结束符 */
    IN_S_ARR_FIRST,        /* '[' 之后：值或 ']' */
    IN_S_DONE
};

enum {
    STR_NONE = 0U,
    STR_KEY  = 1U,
    STR_VALUE = 2U
};

enum {
    STR_PH_NORMAL = 0U,
    STR_PH_ESC,
    STR_PH_UNI,
    STR_PH_LOW           /* 高位代理之后：期待 "\u" 开头 */
};

/*
 * 判断是否为 JSON 允许的四处空白：空格、制表、回车、换行。
 * 仅这四个；其它控制字符不属于 whitespace，会被当作非法 token 处理。
 */
static inline bool in_is_ws(uint8_t c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

/*
 * 数字字符集合（含 '-'、'+'、'.'、'e'/'E'）。
 * 这里只决定“是否继续累积到数字缓冲”，严格文法由 in_num_valid 收尾校验；
 * 因此非法形态（如 "+1"、"1e"）会先被收集，再在结束时被拒绝。
 */
static inline bool in_is_num(uint8_t c)
{
    return (c >= '0' && c <= '9') || c == '-' || c == '+' ||
           c == '.' || c == 'e' || c == 'E';
}

#if !JSON_IN_NO_UNICODE
/*
 * 十六进制字符转数值；非法字符返回 -1。
 * 仅服务于 \uXXXX 的 4 位十六进制解码。
 */
static inline int in_hex(uint8_t c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}
#endif

/*
 * 向字符串缓冲追加一个字节；返回 false 表示“无法继续写入”。
 *
 * 边界：始终为结尾 '\0' 预留 1 字节，故有效上限是 strcap-1。
 * 值字符串在 truncate 选项下可静默丢弃超长部分（返回 true 继续解析），
 * 但键字符串绝不能截断——截断会造成错误匹配，必须让解析失败。
 */
static inline bool in_str_put(json_in_t *s, uint8_t c)
{
    if (s->strlen + 1U >= s->strcap) {
        /* 字符串值可按选项截断；键截断会造成错误匹配，始终报错 */
        return (s->truncate && s->str_role == STR_VALUE);
    }
    s->strbuf[s->strlen++] = (char)c;
    return true;
}

#if !JSON_IN_NO_UNICODE
/*
 * 将 Unicode 码点按 UTF-8 编码写入字符串缓冲（1~4 字节）。
 * 返回 false 表示无法接受：
 *   - cp == 0：'\u0000' 会截断 C 字符串，语义上无法表示，直接拒绝；
 *   - 缓冲不足（in_str_put 失败）。
 * 调用者已负责把代理对合并成单一 cp，这里不再处理 0xD800~0xDFFF。
 */
static bool in_str_utf8(json_in_t *s, uint32_t cp)
{
    if (cp == 0U) {
        return false;               /* "\u0000" 会破坏 C 字符串语义，直接拒绝 */
    }
    if (cp < 0x80U) {
        return in_str_put(s, (uint8_t)cp);
    }
    if (cp < 0x800U) {
        return in_str_put(s, (uint8_t)(0xC0U | (cp >> 6))) &&
               in_str_put(s, (uint8_t)(0x80U | (cp & 0x3FU)));
    }
    if (cp < 0x10000U) {
        return in_str_put(s, (uint8_t)(0xE0U | (cp >> 12))) &&
               in_str_put(s, (uint8_t)(0x80U | ((cp >> 6) & 0x3FU))) &&
               in_str_put(s, (uint8_t)(0x80U | (cp & 0x3FU)));
    }
    return in_str_put(s, (uint8_t)(0xF0U | (cp >> 18))) &&
           in_str_put(s, (uint8_t)(0x80U | ((cp >> 12) & 0x3FU))) &&
           in_str_put(s, (uint8_t)(0x80U | ((cp >> 6) & 0x3FU))) &&
           in_str_put(s, (uint8_t)(0x80U | (cp & 0x3FU)));
}
#endif

/*
 * 开始一个新的字符串（键或值）：重置解码状态机。
 * 必须同时清空所有 unicode 合并字段，避免上次残留的 uni_combine/uni_high
 * 污染本次解析。
 */
static void in_str_begin(json_in_t *s, uint8_t role)
{
    s->str_role = role;
    s->strlen = 0U;
    s->str_phase = STR_PH_NORMAL;
    s->uni_left = 0U;
    s->uni_cp = 0U;
    s->uni_high = 0U;
    s->uni_combine = false;
}

/*
 * 一个完整值结束后推进容器状态机：
 *   - depth==0：根值结束，整份文档完成（done，后续只允许空白）；
 *   - 否则回到 IN_S_AFTER，等待逗号或闭合符。
 */
static inline void in_value_done(json_in_t *s)
{
    if (s->depth == 0U) {
        s->state = IN_S_DONE;
        s->done = true;
    } else {
        s->state = IN_S_AFTER;
    }
}

/*
 * 进入一层容器，记录类型并初始化元素下标。
 * 超过 JSON_IN_MAX_DEPTH 直接失败，防止恶意深层嵌套耗尽栈空间。
 */
static inline bool in_push(json_in_t *s, uint8_t type)
{
    if (s->depth >= JSON_IN_MAX_DEPTH) {
        return false;
    }
    s->stack_type[s->depth] = type;
    s->stack_index[s->depth] = 0U;
    s->depth++;
    return true;
}

static bool in_string_feed(json_in_t *s, uint8_t c);

/*
 * 按 JSON 数字文法严格校验已收集的数字文本：
 *   -?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)?
 * 易错点：
 *   - 前导零只允许单独一个 '0'，'01' 非法；
 *   - 小数点与指数后必须至少有一位数字，'1.' / '1e' 非法；
 *   - 结束时必须恰好消费完整串（i == n），防止夹杂垃圾字符。
 */
static bool in_num_valid(const char *p, uint32_t n)
{
    uint32_t i = 0U;

    if (n == 0U) {
        return false;
    }
    if (p[i] == '-') {
        i++;
    }
    if (i >= n) {
        return false;
    }
    if (p[i] == '0') {
        i++;                                /* 前导零之后不允许再跟数字 */
    } else if (p[i] >= '1' && p[i] <= '9') {
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    } else {
        return false;
    }
    if (i < n && p[i] == '.') {
        i++;
        if (i >= n || p[i] < '0' || p[i] > '9') {
            return false;
        }
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    }
    if (i < n && (p[i] == 'e' || p[i] == 'E')) {
        i++;
        if (i < n && (p[i] == '+' || p[i] == '-')) {
            i++;
        }
        if (i >= n || p[i] < '0' || p[i] > '9') {
            return false;
        }
        while (i < n && p[i] >= '0' && p[i] <= '9') {
            i++;
        }
    }
    return i == n;
}

/*
 * 数字收尾：补 '\0'、校验文法、转 double、回调上报。
 * 仅在遇到非数字字节或 EOF 时调用。
 * 返回 false 表示文法错误、数值转换失败或回调要求中止；
 * 成功后清空 numlen 并推进状态机。num 缓冲区容量由调用方（in_feed）保证。
 */
static bool in_num_finish(json_in_t *s)
{
    double v;
    char *end = NULL;

    s->num[s->numlen] = '\0';
    if (!in_num_valid(s->num, s->numlen)) {
        return false;
    }
    errno = 0;
    v = strtod(s->num, &end);
    if (end == s->num || *end != '\0' || errno == ERANGE) {
        return false;
    }
    if (s->cb != NULL && s->cb->on_number != NULL &&
        !s->cb->on_number(s->ctx, s->num, v)) {
        return false;
    }
    s->numlen = 0U;
    in_value_done(s);
    return true;
}

/*
 * 启动 true/false/null 字面量识别：
 * 记录剩余待匹配后缀（不含首字母）与种类（1=true,2=false,3=null）。
 */
static bool in_lit_start(json_in_t *s, uint8_t c)
{
    switch (c) {
    case 't':
        s->lit_next = "rue";
        s->lit_kind = 1U;
        return true;
    case 'f':
        s->lit_next = "alse";
        s->lit_kind = 2U;
        return true;
    case 'n':
        s->lit_next = "ull";
        s->lit_kind = 3U;
        return true;
    default:
        return false;
    }
}

/*
 * 逐字节匹配字面量后缀；全部匹配完成时触发 on_boolean / on_null 回调。
 * 任一字节不符即失败（简单字面量不做纠错恢复）。
 */
static bool in_lit_feed(json_in_t *s, uint8_t c)
{
    if (c != (uint8_t)*s->lit_next) {
        return false;
    }
    s->lit_next++;
    if (*s->lit_next == '\0') {
        uint8_t kind = s->lit_kind;

        s->lit_next = NULL;
        s->lit_kind = 0U;
        if (s->cb != NULL) {
            if (kind == 3U) {
                if (s->cb->on_null != NULL && !s->cb->on_null(s->ctx)) {
                    return false;
                }
            } else if (s->cb->on_boolean != NULL &&
                       !s->cb->on_boolean(s->ctx, kind == 1U)) {
                return false;
            }
        }
        in_value_done(s);
    }
    return true;
}

/*
 * 字符串状态机单字节输入：
 *   STR_PH_NORMAL 普通字符 / 遇 '"' 收尾 / 遇 '\\' 转义；
 *   STR_PH_ESC    处理简单转义；'u' 转入 4 位十六进制累积；
 *   STR_PH_UNI    累积 4 位十六进制；高代理（D800~DBFF）需等待低代理；
 *   STR_PH_LOW    等待 "\u" 的两个引导字符。
 *
 * 关键点：
 *   - 裸控制字符（< 0x20）非法，必须转义；
 *   - 高位代理后必须紧跟低代理（DC00~DFFF），否则拒绝，避免产出非法 UTF-8；
 *   - 孤立低代理同样拒绝；
 *   - 键与值收尾时走不同回调，键结束后状态切到 IN_S_COLON。
 * 返回 false 表示语法错误、缓冲不足或回调要求中止。
 */
static bool in_string_feed(json_in_t *s, uint8_t c)
{
    switch (s->str_phase) {
    case STR_PH_NORMAL:
        if (c == '"') {
            uint8_t role = s->str_role;

            s->strbuf[s->strlen] = '\0';
            s->str_role = STR_NONE;
            if (role == STR_KEY) {
                if (s->cb != NULL && s->cb->on_member != NULL &&
                    !s->cb->on_member(s->ctx, s->strbuf)) {
                    return false;
                }
                s->state = IN_S_COLON;
            } else {
                if (s->cb != NULL && s->cb->on_string != NULL &&
                    !s->cb->on_string(s->ctx, s->strbuf)) {
                    return false;
                }
                in_value_done(s);
            }
            return true;
        }
        if (c == '\\') {
            s->str_phase = STR_PH_ESC;
            return true;
        }
        if (c < 0x20U) {
            return false;
        }
        return in_str_put(s, c);

    case STR_PH_ESC:
        switch (c) {
        case '"':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '"');
        case '\\': s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\\');
        case '/':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '/');
        case 'b':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\b');
        case 'f':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\f');
        case 'n':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\n');
        case 'r':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\r');
        case 't':  s->str_phase = STR_PH_NORMAL; return in_str_put(s, '\t');
        case 'u':
#if JSON_IN_NO_UNICODE
            return false;
#else
            s->uni_cp = 0U;
            s->uni_left = 4U;
            s->str_phase = STR_PH_UNI;
            return true;
#endif
        default:
            return false;
        }

#if !JSON_IN_NO_UNICODE
    case STR_PH_UNI: {
        int h = in_hex(c);

        if (h < 0) {
            return false;
        }
        s->uni_cp = (s->uni_cp << 4) | (uint32_t)h;
        if (--s->uni_left > 0U) {
            return true;
        }
        {
            uint32_t cp = s->uni_cp;

            if (s->uni_combine) {
                if (cp < 0xDC00U || cp > 0xDFFFU) {
                    return false;
                }
                cp = 0x10000U + ((s->uni_high - 0xD800U) << 10) +
                     (cp - 0xDC00U);
                s->uni_combine = false;
                s->uni_high = 0U;
                s->str_phase = STR_PH_NORMAL;
                return in_str_utf8(s, cp);
            }
            if (cp >= 0xD800U && cp <= 0xDBFFU) {
                s->uni_high = cp;
                s->uni_combine = true;
                s->uni_left = 2U;       /* 先 '\'，再 'u' */
                s->str_phase = STR_PH_LOW;
                return true;
            }
            if (cp >= 0xDC00U && cp <= 0xDFFFU) {
                return false;               /* 孤立的低位代理 */
            }
            s->str_phase = STR_PH_NORMAL;
            return in_str_utf8(s, cp);
        }
    }

    case STR_PH_LOW:
        if (s->uni_left == 2U) {
            if (c != '\\') {
                return false;
            }
            s->uni_left = 1U;
            return true;
        }
        if (c != 'u') {
            return false;
        }
        s->uni_cp = 0U;
        s->uni_left = 4U;
        s->str_phase = STR_PH_UNI;
        return true;
#endif

    default:
        return false;
    }
}

/*
 * 关闭当前容器：校验栈顶类型与闭合符匹配，回调 on_*_end 后出栈。
 * 深度为 0 或类型不符返回 false；关闭后把“容器本身”视为一个已完成的值。
 */
static bool in_close(json_in_t *s, uint8_t type)
{
    if (s->depth == 0U || s->stack_type[s->depth - 1U] != type) {
        return false;
    }
    if (s->cb != NULL) {
        bool (*end)(void *) = (type == 0U) ? s->cb->on_object_end
                                           : s->cb->on_array_end;

        if (end != NULL && !end(s->ctx)) {
            return false;
        }
    }
    s->depth--;
    in_value_done(s);
    return true;
}

/*
 * 处理“值起始位置”的一个字符（根值/数组元素/成员值都走这里）。
 * 数组内先按需上报 on_item（空数组的 ']' 除外），再分派到容器/字符串/
 * 字面量/数字；数字只在此取首字符，其余由 in_feed 累积。
 * 非法起始字符返回 false。
 */
static bool in_value_char(json_in_t *s, uint8_t c)
{
    bool in_array = (s->depth > 0U &&
                     s->stack_type[s->depth - 1U] == 1U);

    if (in_array) {
        if (s->state == IN_S_ARR_FIRST && c == ']') {
            return in_close(s, 1U);
        }
        if (s->cb != NULL && s->cb->on_item != NULL &&
            !s->cb->on_item(s->ctx, s->stack_index[s->depth - 1U]++)) {
            return false;
        }
    }

    switch (c) {
    case '{':
        if (!in_push(s, 0U)) {
            return false;
        }
        if (s->cb != NULL && s->cb->on_object != NULL &&
            !s->cb->on_object(s->ctx)) {
            return false;
        }
        s->state = IN_S_OBJ_KEY;
        return true;
    case '[':
        if (!in_push(s, 1U)) {
            return false;
        }
        if (s->cb != NULL && s->cb->on_array != NULL &&
            !s->cb->on_array(s->ctx)) {
            return false;
        }
        s->state = IN_S_ARR_FIRST;
        return true;
    case '"':
        in_str_begin(s, STR_VALUE);
        return true;
    case 't':
    case 'f':
    case 'n':
        return in_lit_start(s, c);
    default:
        if (c == '-' || (c >= '0' && c <= '9')) {
            s->num[0] = (char)c;
            s->numlen = 1U;
            return true;
        }
        return false;
    }
}

/*
 * 值结束后的分隔处理：对象里只接受 ',' 或 '}'，数组里只接受 ',' 或 ']'。
 * 逗号后必须跟键/值，因此尾逗号会因随后遇到闭合符而报错。
 */
static bool in_after_char(json_in_t *s, uint8_t c)
{
    uint8_t type = s->stack_type[s->depth - 1U];

    if (type == 0U) {
        if (c == ',') {
            s->state = IN_S_OBJ_KEY_STRICT;
            return true;
        }
        if (c == '}') {
            return in_close(s, 0U);
        }
        return false;
    }
    if (c == ',') {
        s->state = IN_S_VALUE;
        return true;
    }
    if (c == ']') {
        return in_close(s, 1U);
    }
    return false;
}

/*
 * 单字节总入口（reprocess 标签用于“字符已读入但需重新分派”）：
 * 优先级：进行中的字符串 > 字面量 > 数字累积 > 空白 > 状态机分派。
 * 数字遇到非数字字节时先收尾，再用同一字节重新走状态机（goto reprocess），
 * 这样 "1}" 里的 '}' 才能被正确当作闭合符处理。
 */
static bool in_feed(json_in_t *s, uint8_t c)
{
reprocess:
    if (s->str_role != STR_NONE) {
        return in_string_feed(s, c);
    }
    if (s->lit_next != NULL) {
        return in_lit_feed(s, c);
    }
    if (s->numlen > 0U) {
        if (in_is_num(c)) {
            if (s->numlen + 1U >= sizeof(s->num)) {
                return false;
            }
            s->num[s->numlen++] = (char)c;
            return true;
        }
        if (!in_num_finish(s)) {
            return false;
        }
        goto reprocess;
    }
    if (in_is_ws(c)) {
        return true;
    }

    switch (s->state) {
    case IN_S_ROOT:
    case IN_S_VALUE:
    case IN_S_ARR_FIRST:
        return in_value_char(s, c);

    case IN_S_OBJ_KEY:
    case IN_S_OBJ_KEY_STRICT:
        if (c == '}' && s->state == IN_S_OBJ_KEY) {
            return in_close(s, 0U);
        }
        if (c == '"') {
            in_str_begin(s, STR_KEY);
            return true;
        }
        return false;

    case IN_S_COLON:
        if (c != ':') {
            return false;
        }
        s->state = IN_S_VALUE;
        return true;

    case IN_S_AFTER:
        return in_after_char(s, c);

    default:
        return false;
    }
}

/*
 * 初始化解析器。strbuf/strcap 由调用方提供，用于键与字符串值的临时缓冲；
 * flags 目前仅识别 JSON_IN_TRUNCATE_STR（值字符串可按缓冲上限截断）。
 * 返回 JSON_IN_ERR_PARAM 表示参数缺失（含 strcap == 0）。
 */
int json_in_init_ex(json_in_t *s, stream_t *io, const json_in_cb_t *cb,
                    void *ctx, char *strbuf, uint32_t strcap, uint32_t flags)
{
    if (s == NULL || io == NULL || strbuf == NULL || strcap == 0U) {
        return JSON_IN_ERR_PARAM;
    }
    memset(s, 0, sizeof(*s));
    s->io = io;
    s->cb = cb;
    s->ctx = ctx;
    s->strbuf = strbuf;
    s->strcap = strcap;
    s->truncate = ((flags & JSON_IN_TRUNCATE_STR) != 0U);
    s->state = IN_S_ROOT;
    return JSON_IN_OK;
}

/* json_in_init_ex 的无选项便捷封装。 */
int json_in_init(json_in_t *s, stream_t *io, const json_in_cb_t *cb, void *ctx,
                 char *strbuf, uint32_t strcap)
{
    return json_in_init_ex(s, io, cb, ctx, strbuf, strcap, 0U);
}

/*
 * 复位为可解析下一份文档的状态；保留 io/cb/ctx/strbuf 等绑定信息。
 * 不改动底层流指针，流中剩余字节保持不动，便于连续解析多份文档。
 */
void json_in_reset(json_in_t *s)
{
    if (s == NULL) {
        return;
    }
    /* 保留 io/cb/ctx/strbuf/strcap/truncate；流中剩余字节保持不动 */
    s->strlen = 0U;
    s->str_role = STR_NONE;
    s->str_phase = STR_PH_NORMAL;
    s->uni_left = 0U;
    s->uni_cp = 0U;
    s->uni_high = 0U;
    s->uni_combine = false;
    s->numlen = 0U;
    s->lit_next = NULL;
    s->lit_kind = 0U;
    s->depth = 0U;
    s->done = false;
    s->err = false;
    s->state = IN_S_ROOT;
}

/*
 * 从 stream_t 逐字节读取并解析，直到完成、暂无可读数据或出错。
 * 返回值：
 *   JSON_IN_DONE  根值完整；
 *   JSON_IN_MORE  已消费字节但尚未完成（后续可继续读）；
 *   JSON_IN_NONE  本轮未读到任何字节（timeout 到期/暂无数据）；
 *   JSON_IN_ERROR 语法或 IO 错误（粘滞，后续调用继续返回错误）。
 * EOF（stream_read 返回负值）时：只有顶层数字可自动收尾成完成状态，
 * 其余不完整输入一律视为错误，避免把被截断的文档当成有效数据。
 */
int json_in_read(json_in_t *s, uint32_t timeout_ms)
{
    uint32_t got = 0U;

    if (s == NULL || s->io == NULL) {
        return JSON_IN_ERROR;
    }
    if (s->err) {
        return JSON_IN_ERROR;
    }
    if (s->done) {
        return JSON_IN_DONE;
    }

    for (;;) {
        uint8_t c;
        int n = stream_read(s->io, &c, 1U, timeout_ms);

        if (n < 0) {
            /*
             * stream_t 约定负返回即关闭/错误（不区分）。
             * 顶层数字在输入结束时收尾；其余不完整输入视为错误。
             */
            if (s->numlen > 0U && s->depth == 0U) {
                if (!in_num_finish(s)) {
                    s->err = true;
                    return JSON_IN_ERROR;
                }
            } else if (!s->done) {
                s->err = true;
                return JSON_IN_ERROR;
            }
            break;
        }
        if (n == 0) {
            break;                          /* 暂无数据 */
        }
        got++;
        if (!in_feed(s, c)) {
            s->err = true;
            return JSON_IN_ERROR;
        }
        if (s->done) {
            break;
        }
    }

    if (s->err) {
        return JSON_IN_ERROR;
    }
    if (s->done) {
        return JSON_IN_DONE;
    }
    return (got > 0U) ? JSON_IN_MORE : JSON_IN_NONE;
}

/*
 * 内存缓冲喂入入口（非阻塞、可分段）。
 * consumed 回填本次实际消费的字节数；出错时包含触发错误的那一字节，
 * 便于调用方定位出错位置。done 之后不再消费剩余数据，直接返回 DONE。
 */
int json_in_feed(json_in_t *s, const void *data, uint32_t len,
                 uint32_t *consumed)
{
    const uint8_t *p = (const uint8_t *)data;
    uint32_t i;

    if (consumed != NULL) {
        *consumed = 0U;
    }
    if (s == NULL || (data == NULL && len > 0U)) {
        return JSON_IN_ERROR;
    }
    if (s->err) {
        return JSON_IN_ERROR;
    }
    if (s->done) {
        return JSON_IN_DONE;
    }

    for (i = 0U; i < len; i++) {
        if (!in_feed(s, p[i])) {
            s->err = true;
            if (consumed != NULL) {
                *consumed = i + 1U;
            }
            return JSON_IN_ERROR;
        }
        if (s->done) {
            i++;
            break;
        }
    }
    if (consumed != NULL) {
        *consumed = i;
    }
    if (s->err) {
        return JSON_IN_ERROR;
    }
    if (s->done) {
        return JSON_IN_DONE;
    }
    return (i > 0U) ? JSON_IN_MORE : JSON_IN_NONE;
}
