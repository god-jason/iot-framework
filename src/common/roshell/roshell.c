/*
 * roshell.c - roshell 实例生命周期、公开 API 与交互会话
 *
 * create / destroy、脚本加载扫描（rs_scan：块配对校验 + 函数登记）、
 * 同步执行（rs_exec / exec_line）、顶层变量读取与错误 / 程序对象工具；
 * 交互会话（接收缓冲 / 行编辑 / 输入任务 / start / shutdown）也在本文件。
 * 词法 / 求值 / 语句解释分别在 roshell_lexer.c / roshell_eval.c /
 * roshell_interp.c，内置函数表在 roshell_func.c，命令行分派在本文件末尾
 * （命令表与参数解析由 src/common/command 提供）。
 */

#include "roshell.h"
#include "roshell_interp.h"
#include "roshell_func.h"
#include "roshell_lexer.h"
#include "cmd_builtin.h"
#include "ros.h"
#include "common.h"

#include <stdarg.h>
#include <string.h>

static void rs_err(rs_err_t *e, int code, uint16_t line, const char *msg)
{
    if (e == NULL) {
        return;
    }
    e->code = code;
    e->line = line;
    strncpy(e->msg, msg, sizeof(e->msg) - 1U);
    e->msg[sizeof(e->msg) - 1U] = '\0';
}

/* ============================== 错误 / 程序对象 ============================== */

void rs_err0(rs_err_t *e, int code, const char *msg)
{
    if (e == NULL) {
        return;
    }
    e->code = code;
    strncpy(e->msg, msg, sizeof(e->msg) - 1U);
    e->msg[sizeof(e->msg) - 1U] = '\0';
}

static void rs_prog_free(rs_prog_t *p)
{
    if (p == NULL) {
        return;
    }
    vec_deinit(&p->funcs);
    map_deinit(&p->func_map);
    if (p->text != NULL) {
        ros_mem_free(p->text);
    }
    if (p->line_off != NULL) {
        ros_mem_free(p->line_off);
    }
    if (p->end_of != NULL) {
        ros_mem_free(p->end_of);
    }
    if (p->line_kind != NULL) {
        ros_mem_free(p->line_kind);
    }
    ros_mem_free(p);
}

void rs_prog_release(rs_prog_t *p)
{
    if (p != NULL && --p->refs == 0U) {
        rs_prog_free(p);
    }
}

const rs_fn_t *rs_find_func(const rs_prog_t *p, const char *name, uint16_t len)
{
    char key[RS_NAME_MAX];
    intptr_t idx;

    if (p == NULL || name == NULL || len == 0U || len >= RS_NAME_MAX) {
        return NULL;
    }
    memcpy(key, name, len);
    key[len] = '\0';
    idx = (intptr_t)map_get_ptr(&p->func_map, key);
    if (idx <= 0) {
        return NULL;
    }
    return (const rs_fn_t *)vec_at(&p->funcs, (uint32_t)(idx - 1));
}
/* ============================== 加载扫描（轻量校验 + 函数登记） ============================== */

typedef struct {
    int      kind;
    uint16_t line;
    bool     has_else;
} rs_pend_t;

/* ============================== 取行 ============================== */

const char *rs_prog_line(const rs_prog_t *p, uint16_t idx,
                         char *buf, uint32_t cap)
{
    if (p == NULL || idx >= p->line_count) {
        return NULL;
    }
    if (p->src != NULL) {
        if (buf == NULL || cap == 0U) {
            return NULL;
        }
        return (p->src(p->src_ctx, idx, buf, cap) < 0) ? NULL : buf;
    }
    return (p->text != NULL) ? (p->text + p->line_off[idx]) : NULL;
}

/*
 * 扫描实现：script != NULL 用内存源（一次性切行），否则用按行源（不缓存全文）。
 * 两者的校验逻辑完全相同，只有取行方式不同。
 */
static rs_prog_t *rs_scan_impl(roshell_t *rs, const char *script,
                               rs_line_src_t src, void *ctx, uint16_t lines)
{
    rs_err_t *err = rs->err;
    rs_prog_t *p;
    vec_t toks;                           /* 行 token 暂存：容量 RS_TOKEN_MAX，逐行复用 */
    rs_pend_t pend[RS_BLOCK_DEPTH];
    uint8_t depth = 0U;
    size_t len = 0U;
    size_t i;
    uint16_t nlines = 0U;
    uint16_t k;
    char lbuf[RS_LINE_MAX];

    memset(&toks, 0, sizeof(toks));
    if (script != NULL) {
        len = strlen(script);
        if (len > RS_SCRIPT_MAX) {
            rs_err(err, RS_ERR_LIMIT, 0U, "script too long");
            return NULL;
        }
        if (len > 0U) {
            nlines = 1U;
            for (i = 0U; i < len; i++) {
                if (script[i] == '\n') {
                    nlines++;
                }
            }
            if (script[len - 1U] == '\n') {
                nlines--;
            }
        }
    } else {
        if (src == NULL || lines == 0U || lines > (uint16_t)RS_LINE_SRC_MAX) {
            rs_err(err, (lines > (uint16_t)RS_LINE_SRC_MAX) ? RS_ERR_LIMIT
                                                           : RS_ERR_PARAM,
                   0U, (lines > (uint16_t)RS_LINE_SRC_MAX) ? "too many lines"
                                                          : "bad parameter");
            return NULL;
        }
        nlines = lines;
    }
    p = (rs_prog_t *)ros_mem_calloc(1U, sizeof(*p));
    if (p != NULL) {
        if (script != NULL) {
            p->text = (char *)ros_mem_malloc(len + 1U);
            p->line_off = (uint16_t *)ros_mem_malloc((size_t)(nlines + 1U) * sizeof(uint16_t));
        } else {
            p->src = src;
            p->src_ctx = ctx;
        }
        p->end_of = (uint16_t *)ros_mem_calloc((size_t)(nlines + 1U), sizeof(uint16_t));
        p->line_kind = (uint8_t *)ros_mem_calloc((size_t)(nlines + 1U), sizeof(uint8_t));
    }
    if (p == NULL ||
        (script != NULL && (p->text == NULL || p->line_off == NULL)) ||
        p->end_of == NULL || p->line_kind == NULL ||
        vec_init(&toks, sizeof(rs_tok_t), RS_TOKEN_MAX) != 0 ||
        vec_init(&p->funcs, sizeof(rs_fn_t), 0U) != 0 ||
        map_init(&p->func_map) != 0) {
        rs_err(err, RS_ERR_RESOURCE, 0U, "out of memory");
        vec_deinit(&toks);
        rs_prog_free(p);
        return NULL;
    }
    p->line_count = nlines;
    /* 切行：换行/回车替换为 \0，行偏移表指向 text（仅内存源） */
    if (script != NULL) {
        i = 0U;
        for (k = 0U; k < nlines; k++) {
            size_t start = i;
            p->line_off[k] = (uint16_t)start;
            while (i < len && script[i] != '\n') {
                p->text[i] = (script[i] == '\r') ? '\0' : script[i];
                i++;
            }
            p->text[i] = '\0';
            if (i - start > (size_t)RS_LINE_MAX - 1U) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "line too long");
                goto fail;
            }
            if (i < len) {
                i++;                      /* 跳过换行 */
            }
        }
    }
    for (k = 0U; k < nlines; k++) {
        const char *line;
        int tn;

        if (p->src != NULL) {
            int32_t got = p->src(p->src_ctx, k, lbuf, (uint32_t)sizeof(lbuf));

            if (got == -2) {                /* 源实现约定：-2 = 行超长 */
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "line too long");
                goto fail;
            }
            if (got < 0) {
                rs_err(err, RS_ERR_NOT_FOUND, (uint16_t)(k + 1U), "read failed");
                goto fail;
            }
            line = lbuf;
        } else {
            line = p->text + p->line_off[k];
        }
        tn = rs_lex(line, &toks);
        const rs_tok_t *t = (const rs_tok_t *)vec_data(&toks);
        int kind;
        int last = tn - 2;                /* 末个实 token 下标 */
        if (t[0].type == RS_TOK_EOF) {
            continue;                     /* 空行 / 纯注释行 */
        }
        if (t[0].type == RS_TOK_VAR) {    /* 赋值 / 后缀自增减语句 */
            if (rs_op(&t[1], "=")) {
                if (t[2].type == RS_TOK_EOF) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "bad assignment");
                    goto fail;
                }
            } else if (rs_op(&t[1], "++") || rs_op(&t[1], "--")) {
                if (t[2].type != RS_TOK_EOF) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "bad assignment");
                    goto fail;
                }
            } else {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "bad assignment");
                goto fail;
            }
            continue;
        }
        if (t[0].type != RS_TOK_WORD) {   /* 表达式语句 */
            (void)last;
            continue;
        }
        kind = rs_line_kind(line);
        p->line_kind[k] = (uint8_t)kind;   /* 供运行期跳转（不读原文） */
        switch (kind) {
        case K_IF:
            if (t[1].type == RS_TOK_EOF) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "if requires condition");
                goto fail;
            }
            if (depth >= RS_BLOCK_DEPTH) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "block nesting too deep");
                goto fail;
            }
            pend[depth].kind = K_IF;
            pend[depth].line = k;
            pend[depth].has_else = false;
            depth++;
            break;
        case K_FOR:
            if (!rs_kw(&t[last], "do")) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "for requires do");
                goto fail;
            }
            {
                int start = (t[1].type == RS_TOK_VAR && rs_op(&t[2], "=")) ? 3 : 1;
                if (start > last - 1) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "for requires list");
                    goto fail;
                }
            }
            if (depth >= RS_BLOCK_DEPTH) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "block nesting too deep");
                goto fail;
            }
            pend[depth].kind = K_FOR;
            pend[depth].line = k;
            pend[depth].has_else = false;
            depth++;
            break;
        case K_WHILE:
            if (t[1].type == RS_TOK_EOF) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "while requires condition");
                goto fail;
            }
            if (depth >= RS_BLOCK_DEPTH) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "block nesting too deep");
                goto fail;
            }
            pend[depth].kind = K_WHILE;
            pend[depth].line = k;
            pend[depth].has_else = false;
            depth++;
            break;
        case K_FUNCTION: {
            uint16_t j;
            uint8_t argc = 0U;
            uint8_t c;
            uint32_t idx;
            rs_fn_t fn;
            if (t[1].type != RS_TOK_WORD || t[1].len >= RS_NAME_MAX) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "bad function name");
                goto fail;
            }
            if (!rs_op(&t[2], "(")) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "bad function header");
                goto fail;
            }
            j = 3U;
            while (t[j].type == RS_TOK_VAR) {
                if (argc >= RS_FUNC_ARGS_MAX) {
                    rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "too many arguments");
                    goto fail;
                }
                if (t[j].len >= RS_VAR_NAME_MAX) {
                    rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "parameter name too long");
                    goto fail;
                }
                argc++;
                if (!rs_op(&t[j + 1U], ",")) {
                    j++;
                    break;
                }
                j += 2U;
            }
            if (!rs_op(&t[j], ")") || (int)j != last) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "bad function header");
                goto fail;
            }
            if (rs_find_func(p, t[1].p, t[1].len) != NULL) {
                rs_err(err, RS_ERR_DUPLICATE, (uint16_t)(k + 1U), "duplicate function");
                goto fail;
            }
            /* 内置函数 / 常量名保留，不允许被 function 重定义 */
            if (rs_func_find(t[1].p, t[1].len) != NULL ||
                rs_const_find(t[1].p, t[1].len) != NULL) {
                rs_err(err, RS_ERR_DUPLICATE, (uint16_t)(k + 1U), "duplicate function");
                goto fail;
            }
            /* 扩展注册函数 / 常量名同样保留 */
            if (rs_ext_func_find(t[1].p, t[1].len) != NULL ||
                rs_ext_const_find(t[1].p, t[1].len) != NULL) {
                rs_err(err, RS_ERR_DUPLICATE, (uint16_t)(k + 1U), "duplicate function");
                goto fail;
            }
            if (vec_size(&p->funcs) >= RS_FUNC_MAX) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "too many functions");
                goto fail;
            }
            memset(&fn, 0, sizeof(fn));
            memcpy(fn.name, t[1].p, t[1].len);
            fn.name[t[1].len] = '\0';
            fn.start = k;
            fn.argc = argc;
            j = 3U;
            for (c = 0U; c < argc; c++) {
                memcpy(fn.args[c], t[j].p + 1, t[j].len - 1U);
                fn.args[c][t[j].len - 1U] = '\0';
                j += rs_op(&t[j + 1U], ",") ? 2U : 1U;
            }
            idx = vec_size(&p->funcs);
            if (vec_push(&p->funcs, &fn) != 0 ||
                !map_put(&p->func_map, fn.name,
                         (void *)(intptr_t)(idx + 1U))) {
                rs_err(err, RS_ERR_RESOURCE, (uint16_t)(k + 1U), "out of memory");
                goto fail;
            }
            if (depth >= RS_BLOCK_DEPTH) {
                rs_err(err, RS_ERR_LIMIT, (uint16_t)(k + 1U), "block nesting too deep");
                goto fail;
            }
            pend[depth].kind = K_FUNCTION;
            pend[depth].line = k;
            pend[depth].has_else = false;
            depth++;
            break;
        }
        case K_ELSEIF:
        case K_ELSE:
            if (depth == 0U || pend[depth - 1U].kind != K_IF) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U),
                       (kind == K_ELSEIF) ? "elseif without if" : "else without if");
                goto fail;
            }
            if (kind == K_ELSEIF) {
                if (pend[depth - 1U].has_else) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "elseif after else");
                    goto fail;
                }
                if (t[1].type == RS_TOK_EOF) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "elseif requires condition");
                    goto fail;
                }
            } else {
                if (pend[depth - 1U].has_else) {
                    rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "duplicate else");
                    goto fail;
                }
                pend[depth - 1U].has_else = true;
            }
            break;
        case K_END:
            if (depth == 0U) {
                rs_err(err, RS_ERR_BLOCK, (uint16_t)(k + 1U), "unmatched end");
                goto fail;
            }
            depth--;
            p->end_of[pend[depth].line] = k;
            break;
        case K_BREAK: {
            uint8_t j;
            bool found = false;
            for (j = 0U; j < depth; j++) {
                if (pend[j].kind == K_FOR || pend[j].kind == K_WHILE) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "break outside loop");
                goto fail;
            }
            break;
        }
        case K_RETURN: {
            uint8_t j;
            bool found = false;
            for (j = 0U; j < depth; j++) {
                if (pend[j].kind == K_FUNCTION) {
                    found = true;
                    break;
                }
            }
            if (!found) {
                rs_err(err, RS_ERR_PARSE, (uint16_t)(k + 1U), "return outside function");
                goto fail;
            }
            break;
        }
        default:                           /* 非关键字 WORD：隐式调用语句或命令行 */
            /* 隐式函数调用语句（规格 §4.5）：执行期按名解析（允许前向引用） */
            /* 其余 WORD 行视为命令行（规格 §8 statement -> command）：
             * 命令表不在引擎内，扫描期放行，运行期由 hook 分派并校验 */
            break;
        }
    }
    if (depth > 0U) {
        rs_err(err, RS_ERR_BLOCK, (uint16_t)(pend[depth - 1U].line + 1U), "unclosed block");
        goto fail;
    }
    vec_deinit(&toks);
    p->refs = 1U;
    return p;
fail:
    vec_deinit(&toks);
    rs_prog_free(p);
    return NULL;
}

rs_prog_t *rs_scan(roshell_t *rs, const char *script)
{
    if (rs == NULL || script == NULL) {
        return NULL;
    }
    return rs_scan_impl(rs, script, NULL, NULL, 0U);
}

rs_prog_t *rs_scan_src(roshell_t *rs, rs_line_src_t src, void *ctx,
                       uint16_t lines)
{
    if (rs == NULL || src == NULL) {
        return NULL;
    }
    return rs_scan_impl(rs, NULL, src, ctx, lines);
}

/* ============================== 公开 API ============================== */

roshell_t *rs_create(void)
{
    roshell_t *rs = (roshell_t *)ros_mem_calloc(1U, sizeof(*rs));
    if (rs == NULL) {
        return NULL;
    }
    if (vec_init(&rs->top.toks, sizeof(rs_tok_t), RS_TOKEN_MAX) != 0) {
        rs_destroy(rs);
        return NULL;
    }
    return rs;
}

void rs_destroy(roshell_t *rs)
{
    if (rs == NULL) {
        return;
    }
    rs_vars_release(&rs->top);
    vec_deinit(&rs->top.toks);
    ros_mem_free(rs);
}

/* 执行一个已扫描好的程序对象（内部调用，负责帧保存/恢复与引用释放） */
static int rs_run_prog(roshell_t *rs, rs_prog_t *prog, rs_err_t *err)
{
    struct rs_prog *sp = rs->prog;
    rs_unit_t *su = rs->unit;
    uint8_t sd = rs->depth;
    rs_err_t *se = rs->err;
    int rc;

    rs->err = err;
    rs->top.pc = 0U;
    rs->top.depth = 0U;
    rs->top.returned = false;
    rs->top.in_func = false;
    memset(&rs->top.ret, 0, sizeof(rs->top.ret));
    rs->prog = prog;
    rs->unit = &rs->top;
    rs->depth = 0U;
    /* 执行帧自持引用：扫描返回的引用在执行结束后统一释放 */
    prog->refs++;
    rc = rs_exec_unit(rs);
    rs_prog_release(prog);

    rs->prog = sp;
    rs->unit = su;
    rs->depth = sd;
    rs->err = se;
    return rc;
}

int rs_exec(roshell_t *rs, const char *script, rs_err_t *err)
{
    rs_err_t *se;
    rs_prog_t *prog;
    int rc;

    if (rs == NULL || script == NULL) {
        rs_err(err, RS_ERR_PARAM, 0U, "bad parameter");
        return RS_ERR_PARAM;
    }
    /* 保存外层错误上下文：允许命令 handler 内重入 rs_exec */
    se = rs->err;
    rs->err = err;
    prog = rs_scan(rs, script);
    rs->err = se;
    if (prog == NULL) {
        return (err != NULL) ? err->code : RS_ERR_PARSE;
    }
    rc = rs_run_prog(rs, prog, err);
    return rc;
}

int rs_exec_src(roshell_t *rs, rs_line_src_t src, void *ctx, uint16_t lines,
                rs_err_t *err)
{
    rs_err_t *se;
    rs_prog_t *prog;
    int rc;

    if (rs == NULL || src == NULL || lines == 0U) {
        rs_err(err, RS_ERR_PARAM, 0U, "bad parameter");
        return RS_ERR_PARAM;
    }
    se = rs->err;
    rs->err = err;
    prog = rs_scan_src(rs, src, ctx, lines);
    rs->err = se;
    if (prog == NULL) {
        return (err != NULL) ? err->code : RS_ERR_PARSE;
    }
    rc = rs_run_prog(rs, prog, err);
    return rc;
}

int rs_exec_line(roshell_t *rs, const char *line, rs_err_t *err)
{
    if (rs == NULL || line == NULL) {
        rs_err(err, RS_ERR_PARAM, 0U, "bad parameter");
        return RS_ERR_PARAM;
    }
    switch (rs_line_kind(line)) {
    case K_IF: case K_ELSEIF: case K_ELSE: case K_END:
    case K_FOR: case K_WHILE: case K_FUNCTION:
        rs_err(err, RS_ERR_PARSE, 1U, "block statement requires script");
        return RS_ERR_PARSE;
    default:
        break;
    }
    return rs_exec(rs, line, err);
}

void rs_set_cmd_hook(roshell_t *rs, rs_cmd_hook_t hook)
{
    if (rs == NULL) {
        return;
    }
    rs->cmd_hook = hook;
}

/* ============================== 顶层变量读取 ============================== */

static rs_var_t *rs_top_var(roshell_t *rs, const char *name)
{
    if (name[0] == '$') {
        name++;
    }
    return rs_var_find(&rs->top, name, (uint16_t)strlen(name));
}

int rs_get_int(roshell_t *rs, const char *name, int32_t *out)
{
    rs_var_t *v;
    if (rs == NULL || name == NULL || out == NULL) {
        return RS_ERR_PARAM;
    }
    v = rs_top_var(rs, name);
    if (v == NULL) {
        return RS_ERR_UNDEF_VAR;
    }
    if (v->type != RS_VAL_INT) {
        return RS_ERR_TYPE;
    }
    *out = v->i;
    return RS_OK;
}

int rs_get_float(roshell_t *rs, const char *name, float *out)
{
    rs_var_t *v;
    if (rs == NULL || name == NULL || out == NULL) {
        return RS_ERR_PARAM;
    }
    v = rs_top_var(rs, name);
    if (v == NULL) {
        return RS_ERR_UNDEF_VAR;
    }
    if (v->type != RS_VAL_FLOAT) {
        return RS_ERR_TYPE;
    }
    *out = v->f;
    return RS_OK;
}

int rs_get_bool(roshell_t *rs, const char *name, bool *out)
{
    rs_var_t *v;
    if (rs == NULL || name == NULL || out == NULL) {
        return RS_ERR_PARAM;
    }
    v = rs_top_var(rs, name);
    if (v == NULL) {
        return RS_ERR_UNDEF_VAR;
    }
    if (v->type != RS_VAL_BOOL) {
        return RS_ERR_TYPE;
    }
    *out = v->b;
    return RS_OK;
}

int rs_get_str(roshell_t *rs, const char *name, char *buf, uint32_t cap)
{
    rs_var_t *v;
    uint32_t n;
    if (rs == NULL || name == NULL || buf == NULL || cap == 0U) {
        return RS_ERR_PARAM;
    }
    v = rs_top_var(rs, name);
    if (v == NULL) {
        return RS_ERR_UNDEF_VAR;
    }
    if (v->type != RS_VAL_STRING) {
        return RS_ERR_TYPE;
    }
    n = v->slen;
    if (n > cap - 1U) {
        n = cap - 1U;
    }
    memcpy(buf, v->str, n);
    buf[n] = '\0';
    return RS_OK;
}

/* ============================== 命令分派（src/common/command） ==============================
 *
 * 命令表、参数辅助与状态机均由 src/common/command 提供：
 *   cmd_register / cmd_find / cmd_run_to / cmd_tick / cmd_stop
 * 本文件只负责：
 *   - 首次使用时初始化命令表并登记内建命令（cmd_builtin）；
 *   - 把一行文本切成命令名 + 原始参数串；
 *   - '-' 前缀异步启动的持续命令登记到实例的 jobs[]，由 shell 任务轮转；
 *   - exit（CMD_EXIT_RC）映射为会话退出请求。
 */

#define RS_CMD_ARGC_MAX     16U     /* 单行最多 token 数 */

static bool s_builtin_ready;

/* 输出到会话流；会话未绑定或 rs 为空时落到当前任务 stdio */
static void rs_out_printf(roshell_t *rs, const char *fmt, ...)
{
    char buf[96];
    va_list ap;
    stream_t *out = ((rs != NULL) && (rs->out != NULL)) ? rs->out : ros_stdio();
    int n;

    va_start(ap, fmt);
    n = str_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n > 0) {
        (void)stream_write(out, buf, (uint32_t)n);
    }
}

/* 惰性初始化命令表并登记内建命令（幂等） */
static void rs_cmd_ensure(void)
{
    if (s_builtin_ready) {
        return;
    }
    if (cmd_table_init() == 0) {
        (void)cmd_builtin_register();
    }
    s_builtin_ready = true;
}

/* 取空闲作业槽；实例为空或槽满返回 NULL */
static rs_job_t *rs_job_alloc(roshell_t *rs)
{
    uint32_t i;

    if (rs == NULL) {
        return NULL;
    }
    for (i = 0U; i < RS_JOB_MAX; i++) {
        if (!rs->jobs[i].used) {
            return &rs->jobs[i];
        }
    }
    return NULL;
}

/* 命令行里命令名之后的原始参数串（跳过前导空白与 '-' 前缀的命令名） */
static const char *rs_args_of(const char *line)
{
    const char *p = line;

    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p == '-' && p[1] != '\0') {
        p++;
    }
    while (*p != '\0' && *p != ' ' && *p != '\t') {
        p++;
    }
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

/*
 * 执行一条命令：
 *   bg=false 同步执行，持续命令在此轮转 on_tick 直到结束；
 *   bg=true  '-' 异步启动，on_start 返回 RUNNING 后立即返回，交给 tick_all。
 * 返回命令结束码（0 成功；异步启动返回 0）。
 */
static int rs_cmd_exec(roshell_t *rs, const cmd_t *cmd, const char *args,
                       bool bg)
{
    cmd_ctx_t stack_ctx;
    cmd_ctx_t *ctx = &stack_ctx;
    rs_job_t *job = NULL;
    stream_t *out;
    char *cwd;
    uint32_t cwd_cap;
    int rc;

    if (cmd == NULL) {
        return RS_ERR_PARAM;
    }
    rs_cmd_ensure();
    out = ((rs != NULL) && (rs->out != NULL)) ? rs->out : ros_stdio();
    cwd = (rs != NULL) ? rs->cwd : NULL;
    cwd_cap = (rs != NULL) ? (uint32_t)sizeof(rs->cwd) : 0U;

    if (bg) {
        job = rs_job_alloc(rs);
        if (job == NULL) {
            rs_out_printf(rs, "ERR: too many jobs\n");
            return -RS_ERR_RESOURCE;
        }
        job->used = true;
        job->async = true;
        job->cmd = cmd;
        ctx = &job->ctx;
    }

    rc = cmd_run_to(cmd, args, ctx, out, rs, cwd, cwd_cap);
    if (rc == CMD_EXIT_RC) {            /* exit：请求会话退出 */
        if (rs != NULL) {
            rs->exit_req = true;
            rs->finished = true;
        }
        if (job != NULL) {
            job->used = false;
        }
        return 0;
    }
    if (rc != 0) {                      /* on_start 失败 */
        if (job != NULL) {
            job->used = false;
        }
        return rc;
    }
    if (ctx->state != CMD_STATE_RUNNING) {
        if (job != NULL) {
            job->used = false;
        }
        return 0;
    }
    /* 一次性命令：没有 on_tick 也没设 deadline，on_start 已完成 */
    if (cmd->on_tick == NULL && ctx->deadline == 0U) {
        if (job != NULL) {
            job->used = false;
        }
        return 0;
    }
    if (ctx->finished) {
        if (job != NULL) {
            job->used = false;
        }
        return ctx->result;
    }
    if (bg) {
        return 0;                       /* 交给 rs_cmd_tick_all */
    }

    /* 同步：原地轮转 on_tick / deadline 直到结束 */
    while (!ctx->finished) {
        if (cmd_tick(cmd, ctx)) {
            break;
        }
        ros_sleep_ms(1U);
    }
    rc = ctx->result;
    if (job != NULL) {
        job->used = false;
    }
    return rc;
}

/* shell 任务每轮调用：推进一步本实例的异步持续命令 */
void rs_cmd_tick_all(roshell_t *rs)
{
    uint32_t i;

    if (rs == NULL) {
        return;
    }
    for (i = 0U; i < RS_JOB_MAX; i++) {
        rs_job_t *job = &rs->jobs[i];

        if (!job->used || !job->async || job->cmd == NULL) {
            continue;
        }
        if (cmd_tick(job->cmd, &job->ctx) || job->ctx.finished) {
            job->used = false;
        }
    }
}

/* 本实例是否存在运行中的异步持续命令 */
bool rs_cmd_has_async(roshell_t *rs)
{
    uint32_t i;

    if (rs == NULL) {
        return false;
    }
    for (i = 0U; i < RS_JOB_MAX; i++) {
        const rs_job_t *job = &rs->jobs[i];

        if (job->used && job->async && job->ctx.state == CMD_STATE_RUNNING) {
            return true;
        }
    }
    return false;
}

/* 脚本引擎的命令 hook：只处理命令名行，返回 1 表示已处理 */
static int rs_cmd_hook(roshell_t *rs, const char *line, int *ret)
{
    char buf[RS_LINE_MAX];
    char *argv[RS_CMD_ARGC_MAX];
    const cmd_t *cmd;
    bool bg = false;
    int argc;
    int rc;

    if (line == NULL || ret == NULL) {
        return 0;
    }
    rs_cmd_ensure();
    argc = cmd_args_split(line, buf, sizeof(buf), argv, (int)RS_CMD_ARGC_MAX);
    if (argc <= 0) {
        return 0;
    }
    if (argv[0][0] == '-' && argv[0][1] != '\0') {   /* 持续命令：异步启动 */
        bg = true;
        argv[0]++;
    }
    cmd = cmd_find(argv[0]);
    if (cmd == NULL) {
        return 0;
    }
    rc = rs_cmd_exec(rs, cmd, rs_args_of(line), bg);
    *ret = rc;
    return 1;
}

void rs_cmd_install(roshell_t *rs)
{
    rs_cmd_ensure();
    if (rs != NULL) {
        rs_set_cmd_hook(rs, rs_cmd_hook);
    }
}

int rs_cmd_dispatch(roshell_t *rs, const char *line)
{
    char buf[RS_LINE_MAX];
    char *argv[RS_CMD_ARGC_MAX];
    const cmd_t *cmd;
    bool bg = false;
    int argc;
    int rc;

    if (line == NULL) {
        return RS_ERR_PARAM;
    }
    rs_cmd_ensure();
    argc = cmd_args_split(line, buf, sizeof(buf), argv, (int)RS_CMD_ARGC_MAX);
    if (argc <= 0) {
        return RS_OK;                       /* 空行 */
    }
    /* '-' 前缀：持续命令异步启动，不等待结束 */
    if (argv[0][0] == '-' && argv[0][1] != '\0') {
        bg = true;
        argv[0]++;
    }
    cmd = cmd_find(argv[0]);
    if (cmd != NULL) {
        rc = rs_cmd_exec(rs, cmd, rs_args_of(line), bg);
        return (bg && rc == 0) ? RS_OK : rc;
    }
    /* 不是命令（'-' 时可能是脚本一元负号）：落到脚本路径 */
    if (rs == NULL) {
        rs_out_printf(NULL, "ERR %d: no roshell instance\n", RS_ERR_PARAM);
        return -RS_ERR_PARAM;
    }
    {
        rs_err_t err;

        (void)memset(&err, 0, sizeof(err));
        rc = rs_exec_line(rs, line, &err);
        if (rc != RS_OK) {
            if (err.msg[0] != '\0') {
                rs_out_printf(rs, "ERR %d (line %u): %s\n", err.code,
                              (unsigned)err.line, err.msg);
            } else {
                rs_out_printf(rs, "ERR %d (line %u)\n", rc,
                              (unsigned)err.line);
            }
        }
    }
    return rc;
}
