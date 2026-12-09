/*
 * roshell_lexer.c - roshell 词法分析
 *
 * 单行就地词法（规格 §2）：token 切分、字符分类、关键字 / 运算符匹配、
 * 字符串去转义与行首关键字分类。token 数组由调用方（加载扫描 / 求值 /
 * 语句解释）提供，本文件不持有状态。
 */

#include "roshell.h"
#include "roshell_lexer.h"

#include <string.h>

/* 判断是否为标识符字符（字母或下划线）
 * 参数：c 待判定字符
 * 返回：a-z / A-Z / '_' 为 true
 * 说明：仅识别 ASCII，非 ASCII 或数字首字符都会被当作非法标识符起点。 */
bool rs_is_alpha(char c)
{
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

/* 判断是否为 ASCII 十进制数字
 * 参数：c 待判定字符
 * 返回：'0'..'9' 为 true
 * 说明：用于标识符续字符与数字 token 扫描。 */
bool rs_is_digit(char c)
{
    return c >= '0' && c <= '9';
}

/* 判断是否为行内空白
 * 参数：c 待判定字符
 * 返回：空格 / '\t' / '\r' 为 true
 * 说明：单行词法不含 '\n'，行尾换行由调用方预先去除；'\r' 兼容 CRLF 文本。 */
bool rs_is_space(char c)
{
    return c == ' ' || c == '\t' || c == '\r';
}

/* 关键字/单词精确匹配（大小写敏感，规格 §2）
 * 参数：t 待匹配 token，s 目标关键字
 * 返回：类型为 WORD 且长度、内容完全一致时 true；t 为 NULL 或类型不符 false
 * 说明：区分大小写；不做前缀匹配，避免 "ifx" 被误判为 "if"。 */
bool rs_kw(const rs_tok_t *t, const char *s)
{
    uint16_t n;
    if (t == NULL || t->type != RS_TOK_WORD) {
        return false;
    }
    n = (uint16_t)strlen(s);
    return t->len == n && memcmp(t->p, s, n) == 0;
}

/* 运算符 token 匹配
 * 参数：t 待匹配 token，s 目标运算符字符串
 * 返回：类型为 OP 且长度、内容完全一致时 true；t 为 NULL 或类型不符 false
 * 说明：与 rs_kw 对称，供解析器识别 "&&"、"++" 等固定串。 */
bool rs_op(const rs_tok_t *t, const char *s)
{
    uint16_t n;
    if (t == NULL || t->type != RS_TOK_OP) {
        return false;
    }
    n = (uint16_t)strlen(s);
    return t->len == n && memcmp(t->p, s, n) == 0;
}
/* ============================== 词法 ============================== */

/* 单行词法分析：把一行文本切成 token 并追加 EOF
 * 参数：text 为单行文本（NUL 结尾），toks 输出向量（容量预分配）
 * 返回：写入的 token 总数（含 EOF）；text/toks 为 NULL 返回 0
 * 说明：先 vec_clear；遇到 ';' 或 "//" 视为行尾注释停止；末尾无条件追加
 *   一个 RS_TOK_EOF。字符串 token 保留双引号原文，求值阶段再 rs_str_unescape。
 * 边界/易错点：token 上限 RS_TOKEN_MAX，循环条件预留 EOF 位后停止，超出
 *   部分被静默丢弃（不报错）；未闭合字符串只保存开引号长度 1，留给求值报错；
 *   数字支持小数与 e/E 指数，指数非法时回退，不把 e 当指数；运算符双字符
 *   优先（含 ++/--），逗号是独立 token 供 for/实参分隔。
 * 内存：token 的 p 指向 text，调用方须保证 text 生命周期覆盖后续求值。 */
int rs_lex(const char *text, vec_t *toks)
{
    uint16_t i = 0U;
    rs_tok_t tok;

    if (text == NULL || toks == NULL) {
        return 0;
    }
    vec_clear(toks);
    /* 末尾预留 EOF 位；token 总数不超过 RS_TOKEN_MAX（容量预分配，不扩容） */
    while (text[i] != '\0' && vec_size(toks) + 1U < RS_TOKEN_MAX) {
        char c = text[i];

        if (rs_is_space(c)) {
            i++;
            continue;
        }
        if (c == ';') {                     /* 注释：token 边界，到行尾 */
            break;
        }
        if (c == '/' && text[i + 1U] == '/') {
            break;
        }
        memset(&tok, 0, sizeof(tok));
        tok.p = &text[i];
        if (c == '"') {                     /* 字符串：含引号保存，求值去转义 */
            uint16_t quote = i;

            i++;
            while (text[i] != '\0') {
                if (text[i] == '\\' && text[i + 1U] == '"') {
                    i = (uint16_t)(i + 2U);
                    continue;
                }
                if (text[i] == '"') {
                    break;
                }
                i++;
            }
            tok.type = RS_TOK_STRING;
            tok.p = &text[quote];
            if (text[i] == '"') {
                tok.len = (uint16_t)(i - quote + 1U);
                i++;
            } else {
                tok.len = 1U;               /* 未闭合：只留开引号，求值报错 */
            }
        } else if (c == '$') {
            uint16_t start = i;

            i++;
            while (rs_is_alpha(text[i]) || rs_is_digit(text[i])) {
                i++;
            }
            tok.type = RS_TOK_VAR;
            tok.p = &text[start];
            tok.len = (uint16_t)(i - start);
        } else if (rs_is_digit(c) || (c == '.' && rs_is_digit(text[i + 1U]))) {
            uint16_t start = i;
            bool is_float = false;

            while (rs_is_digit(text[i])) {
                i++;
            }
            if (text[i] == '.') {
                is_float = true;
                i++;
                while (rs_is_digit(text[i])) {
                    i++;
                }
            }
            if (text[i] == 'e' || text[i] == 'E') {
                uint16_t save = i;

                i++;
                if (text[i] == '+' || text[i] == '-') {
                    i++;
                }
                if (rs_is_digit(text[i])) {
                    is_float = true;
                    while (rs_is_digit(text[i])) {
                        i++;
                    }
                } else {
                    i = save;               /* 不是指数，回退 */
                }
            }
            tok.type = RS_TOK_NUMBER;
            tok.p = &text[start];
            tok.len = (uint16_t)(i - start);
            /* 手工数值转换（裸机可用，不依赖 strtof） */
            {
                uint32_t ip = 0U;
                float frac = 0.0f;
                float scale = 0.1f;
                bool dot = false;
                uint16_t k;

                for (k = 0U; k < tok.len; k++) {
                    char d = tok.p[k];

                    if (d == '.') {
                        dot = true;
                    } else if (d == 'e' || d == 'E') {
                        break;
                    } else if (rs_is_digit(d)) {
                        if (dot) {
                            frac += (float)(d - '0') * scale;
                            scale *= 0.1f;
                        } else {
                            ip = ip * 10U + (uint32_t)(d - '0');
                        }
                    }
                }
                tok.ival = (int32_t)ip;
                tok.fval = (float)ip + frac;
                tok.is_float = is_float;
                for (k = 0U; k < tok.len; k++) {
                    if (tok.p[k] == 'e' || tok.p[k] == 'E') {
                        int32_t exp = 0;
                        bool eneg = false;
                        float escale = 1.0f;

                        k++;
                        if (k < tok.len && (tok.p[k] == '+' || tok.p[k] == '-')) {
                            eneg = (tok.p[k] == '-');
                            k++;
                        }
                        while (k < tok.len && rs_is_digit(tok.p[k])) {
                            exp = exp * 10 + (tok.p[k] - '0');
                            k++;
                        }
                        while (exp-- > 0) {
                            escale *= 10.0f;
                        }
                        tok.fval = eneg ? (tok.fval / escale) : (tok.fval * escale);
                        break;
                    }
                }
            }
        } else if (rs_is_alpha(c)) {
            uint16_t start = i;

            while (rs_is_alpha(text[i]) || rs_is_digit(text[i])) {
                i++;
            }
            tok.type = RS_TOK_WORD;
            tok.p = &text[start];
            tok.len = (uint16_t)(i - start);
        } else {
            /* 运算符：双字符优先（含 ++ --）；逗号作为独立 token（for/call 分隔） */
            char c2 = text[i + 1U];

            tok.type = RS_TOK_OP;
            if ((c == '=' && c2 == '=') || (c == '!' && c2 == '=') ||
                (c == '<' && c2 == '=') || (c == '>' && c2 == '=') ||
                (c == '&' && c2 == '&') || (c == '|' && c2 == '|') ||
                (c == '+' && c2 == '+') || (c == '-' && c2 == '-')) {
                tok.len = 2U;
                i = (uint16_t)(i + 2U);
            } else {
                tok.len = 1U;
                i++;
            }
        }
        if (vec_push(toks, &tok) != 0) {
            break;                          /* 预分配容量下不会失败 */
        }
    }
    memset(&tok, 0, sizeof(tok));
    tok.type = RS_TOK_EOF;
    (void)vec_push(toks, &tok);
    return (int)vec_size(toks);
}

/* 取字符串 token 的去转义内容；未闭合返回 false
 * 参数：t 字符串 token，dst/cap 输出缓冲，out_len 回写结果长度
 * 返回：成功 true；非 STRING、长度过短、缓冲不足或未闭合返回 false
 * 说明：跳过首引号，只在遇到 \" 时消除反斜杠，其余字符原样保留（不支持
 *   \n/\t 等转义，保持与词法一致）；末字符视为右引号不拷贝。
 * 边界：o+1 >= cap 时返回 false，不产生部分结果；调用方须提供可容纳
 *   原文长度的缓冲。 */
bool rs_str_unescape(const rs_tok_t *t, char *dst, uint16_t cap, uint16_t *out_len)
{
    uint16_t i = 1U;
    uint16_t o = 0U;
    if (t->type != RS_TOK_STRING || t->len < 2U) {
        return false;
    }
    while (i + 1U < t->len) {              /* 末字符是右引号 */
        char c = t->p[i];
        if (c == '\\' && t->p[i + 1U] == '"') {
            c = '"';
            i++;
        }
        if (o + 1U >= cap) {
            return false;
        }
        dst[o++] = c;
        i++;
    }
    dst[o] = '\0';
    *out_len = o;
    return true;
}

/* ============================== 行首关键字分类 ============================== */

static const char *const rs_kws[] = {
    "if", "elseif", "else", "end", "for", "while",
    "function", "break", "return"
};

/* 只识别行首关键字（大小写敏感），用于扫描与 if 链深度扫描
 * 参数：line 单行文本
 * 返回：K_IF/…/K_RETURN 枚举值，非关键字返回 K_NONE
 * 说明：跳过前导空白后取首个标识符（字母开头，字母/数字/下划线续），
 *   超过 RS_NAME_MAX 或非字母开头直接 K_NONE；再与静态表精确比较。
 * 注意：只分类行首词，行内出现的 if/end 等不参与；不校验语法是否合法
 *   （如 if 缺条件仍返回 K_IF，由执行阶段报错）。 */
int rs_line_kind(const char *line)
{
    char buf[RS_NAME_MAX];
    uint16_t i = 0U;
    uint16_t n = 0U;
    uint32_t k;
    while (rs_is_space(line[i])) {
        i++;
    }
    if (!rs_is_alpha(line[i])) {
        return K_NONE;
    }
    while (rs_is_alpha(line[i]) || rs_is_digit(line[i])) {
        if (n + 1U < sizeof(buf)) {
            buf[n++] = line[i];
        } else {
            return K_NONE;
        }
        i++;
    }
    buf[n] = '\0';
    for (k = 0U; k < sizeof(rs_kws) / sizeof(rs_kws[0]); k++) {
        if (strcmp(buf, rs_kws[k]) == 0) {
            return (int)(K_IF + k);
        }
    }
    return K_NONE;
}
