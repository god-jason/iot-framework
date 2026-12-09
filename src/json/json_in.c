/*
 * json_in.c - JSON 流式反序列化（stream_t）
 *
 * 逐字节读取的递归下降状态机；不阻塞（timeout 透传 stream_read），
 * 通过回调上报对象/数组/成员/元素与标量值。
 */

#include "json_in.h"
#include "strconv.h"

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

static inline bool in_is_ws(uint8_t c)
{
    return (c == ' ' || c == '\t' || c == '\r' || c == '\n');
}

static inline bool in_is_num(uint8_t c)
{
    return (c >= '0' && c <= '9') || c == '-' || c == '+' ||
           c == '.' || c == 'e' || c == 'E';
}

#if !JSON_IN_NO_UNICODE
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

static inline void in_value_done(json_in_t *s)
{
    if (s->depth == 0U) {
        s->state = IN_S_DONE;
        s->done = true;
    } else {
        s->state = IN_S_AFTER;
    }
}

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

/* JSON 数字文法：-?(0|[1-9][0-9]*)(\.[0-9]+)?([eE][+-]?[0-9]+)? */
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

static bool in_num_finish(json_in_t *s)
{
    double v;

    s->num[s->numlen] = '\0';
    if (!in_num_valid(s->num, s->numlen) ||
        !strconv_to_double(s->num, &v)) {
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

int json_in_init(json_in_t *s, stream_t *io, const json_in_cb_t *cb, void *ctx,
                 char *strbuf, uint32_t strcap)
{
    return json_in_init_ex(s, io, cb, ctx, strbuf, strcap, 0U);
}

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
