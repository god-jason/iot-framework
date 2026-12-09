/*
 * roshell_interp.c - roshell 语句解释器（规格 §3 / §4 / §8）
 *
 * 块帧栈管理、if/for/while 控制流推进、赋值语句、隐式函数调用语句、
 * 函数体执行（rs_call_body）与按行号解释入口（rs_exec_unit）。
 */

#include "roshell.h"
#include "roshell_interp.h"
#include "roshell_func.h"
#include "roshell_lexer.h"
#include "ros.h"
#include "common.h"

#include <string.h>

/* ============================== 运行时 ============================== */

int rs_exec_unit(roshell_t *rs);

/* 压入一个块帧（if/for/while 进入时）
 * 参数：type 块类型（RS_BLK_*），start/end 为本行与配对 end 行号
 * 返回：成功 0；超过 RS_BLOCK_DEPTH 返回 -1（调用方转 RS_ERR_LIMIT）
 * 说明：帧槽来自 ctx->frames 预分配数组，depth 自增；count/idx/taken 清零。
 * 边界：嵌套过深时拒绝，防止块栈溢出。 */
static int rs_frame_push(rs_unit_t *ctx, uint8_t type, uint16_t start, uint16_t end)
{
    rs_frame_t *f;
    if (ctx->depth >= RS_BLOCK_DEPTH) {
        return -1;
    }
    f = &ctx->frames[ctx->depth++];
    f->type = type;
    f->start = start;
    f->end = end;
    f->count = 0U;
    f->idx = 0U;
    f->taken = false;
    return 0;
}

/* if/elseif 分支处理：本支被取则进体，否则跳到同级下一分支或 end 之后
 * 参数：hdr 当前 if/elseif 行号，栈顶帧为其所属 if
 * 说明：要求 f->taken 已由调用方写好。未取时从 hdr+1 扫描到 f->end，用
 *   line_kind 的嵌套深度 d 区分内层块，跳过内层 if/for/while/function...end，
 *   找到同级 elseif/else 则定位到该行；全部未命中则弹帧并跳到 end 之后。
 * 易错点：只依赖扫描期记录的 line_kind，不重新读取原文；d 只在同一层
 *   判断分支，深层 end 不得被误当成本 if 的结束。 */
static void rs_if_advance(roshell_t *rs, uint16_t hdr)
{
    rs_unit_t *ctx = rs->unit;
    rs_frame_t *f = &ctx->frames[ctx->depth - 1U];
    uint16_t i;
    int d = 0;
    if (f->taken) {
        ctx->pc = (uint16_t)(hdr + 1U);
        return;
    }
    for (i = (uint16_t)(hdr + 1U); i < f->end; i++) {
        /* 扫描期已记录每行分类：按行源（文件）时无需再读原文 */
        int kind = (int)rs->prog->line_kind[i];
        if (kind == K_IF || kind == K_FOR || kind == K_WHILE || kind == K_FUNCTION) {
            d++;
        } else if (kind == K_END) {
            if (d == 0) {
                ctx->depth--;
                ctx->pc = (uint16_t)(i + 1U);
                return;
            }
            d--;
        } else if ((kind == K_ELSEIF || kind == K_ELSE) && d == 0) {
            ctx->pc = i;
            return;
        }
    }
    ctx->depth--;
    ctx->pc = (uint16_t)(f->end + 1U);
}

/* 赋值 / 自增自减语句（行首为变量 token）
 * 参数：t/tn 为整行 token（t[0] 必为 VAR），tn 含 EOF
 * 返回：RS_OK 或错误码（解析/类型/变量上限/未定义变量）
 * 说明：形如 $x = expr 时求值并新建/覆盖变量；否则 $x++/$x-- 原地增减，
 *   要求变量已存在且为 INT/FLOAT（字符串/BOOL 报类型错误）。
 * 边界：右值为 NONE（如函数无返回）报 RS_ERR_TYPE；变量表满报 RS_ERR_LIMIT。
 *   赋值时变量名取 t[0].p+1 去掉 '$' 前缀。 */
static int rs_stmt_assign(roshell_t *rs, const rs_tok_t *t, int tn)
{
    rs_value_t v;
    rs_var_t *var;
    int rc;
    if (rs_op(&t[1], "=")) {
        rc = rs_eval_tokens(rs, t, tn, 2, &v);
        if (rc != RS_OK) {
            if (rc == RS_ERR_PARSE) {
                rs_err0(rs->err, rc, "bad assignment");
            }
            return rc;
        }
        if (v.type == RS_VAL_NONE) {
            rs_err0(rs->err, RS_ERR_TYPE, "no return value");
            return RS_ERR_TYPE;
        }
        var = rs_var_alloc(rs->unit, t[0].p + 1, (uint16_t)(t[0].len - 1U));
        if (var == NULL) {
            rs_err0(rs->err, RS_ERR_LIMIT, "too many variables");
            return RS_ERR_LIMIT;
        }
        rs_var_store(var, &v);
        return RS_OK;
    }
    var = rs_var_find(rs->unit, t[0].p + 1, (uint16_t)(t[0].len - 1U));
    if (var == NULL) {
        rs_err0(rs->err, RS_ERR_UNDEF_VAR, "undefined variable");
        return RS_ERR_UNDEF_VAR;
    }
    if (var->type != RS_VAL_INT && var->type != RS_VAL_FLOAT) {
        return rs_type_err(rs, "type mismatch");
    }
    if (var->type == RS_VAL_INT) {
        var->i += rs_op(&t[1], "++") ? 1 : -1;
    } else {
        var->f += rs_op(&t[1], "++") ? 1.0f : -1.0f;
    }
    return RS_OK;
}

typedef struct { const char *p; uint16_t len; } rs_seg_t;

/* 解析 for 行：顶层逗号切出列表段（指向 prog->text 原文），可选 $i= 绑定
 * 参数：t/tn 整行 token；items/count 输出列表段；bp/blen 输出绑定变量名
 * 返回：RS_OK；缺少 do/列表/项过多返回 RS_ERR_PARSE/RS_ERR_LIMIT
 * 说明：要求最后一个有效 token 为 "do"；可选的 $i= 前缀决定首项起点；
 *   用括号深度 d 屏蔽嵌套括号内的逗号，只在顶层切分。
 * 边界：项数上限 RS_FOR_ITEMS_MAX；seg<0 表示出现空段（如连续逗号）
 *   或缺少列表，直接报语法错误。 */
static int rs_for_parse(roshell_t *rs, const rs_tok_t *t, int tn,
                        rs_seg_t *items, uint16_t *count,
                        const char **bp, uint16_t *blen)
{
    int last = tn - 2;
    int start;
    int i;
    int d = 0;
    int seg = -1;
    uint16_t c = 0U;
    *bp = NULL;
    *blen = 0U;
    *count = 0U;
    if (!rs_kw(&t[last], "do")) {
        rs_err0(rs->err, RS_ERR_PARSE, "for requires do");
        return RS_ERR_PARSE;
    }
    if (t[1].type == RS_TOK_VAR && rs_op(&t[2], "=")) {
        *bp = t[1].p + 1;
        *blen = (uint16_t)(t[1].len - 1U);
        start = 3;
    } else {
        start = 1;
    }
    for (i = start; i < last; i++) {
        if (t[i].type == RS_TOK_OP) {
            if (rs_op(&t[i], "(")) {
                d++;
            } else if (rs_op(&t[i], ")")) {
                d--;
            } else if (rs_op(&t[i], ",") && d == 0) {
                if (seg < 0) {
                    rs_err0(rs->err, RS_ERR_PARSE, "for requires list");
                    return RS_ERR_PARSE;
                }
                if (c >= RS_FOR_ITEMS_MAX) {
                    rs_err0(rs->err, RS_ERR_LIMIT, "too many items");
                    return RS_ERR_LIMIT;
                }
                items[c].p = t[seg].p;
                items[c].len = (uint16_t)(t[i].p - t[seg].p);
                c++;
                seg = -1;
                continue;
            }
        }
        if (seg < 0) {
            seg = i;
        }
    }
    if (seg < 0) {
        rs_err0(rs->err, RS_ERR_PARSE, "for requires list");
        return RS_ERR_PARSE;
    }
    if (c >= RS_FOR_ITEMS_MAX) {
        rs_err0(rs->err, RS_ERR_LIMIT, "too many items");
        return RS_ERR_LIMIT;
    }
    items[c].p = t[seg].p;
    items[c].len = (uint16_t)((t[last - 1].p + t[last - 1].len) - t[seg].p);
    *count = (uint16_t)(c + 1U);
    return RS_OK;
}

/* 惰性求值第 idx 项：原文拷入栈缓冲后重新词法（覆盖 ctx->toks 安全）
 * 参数：t/tn 为 for 行 token，idx 当前项下标
 * 返回：RS_OK 或错误码；idx 越界时返回 rs_for_parse 的结果（通常 0）
 * 说明：每次迭代重新解析并求值单项，避免预先把所有表达式都求出来；结果
 *   可选写入 $i 绑定变量（不绑定则只求值、丢弃）。
 * 边界/易错点：单项长度须 < RS_LINE_MAX；重新词法会覆盖 rs->unit->toks，
 *   因此迭代期间不能持有旧 token 指针；栈缓冲 ibuf 大小与行上限一致。 */
static int rs_for_step(roshell_t *rs, const rs_tok_t *t, int tn, uint16_t idx)
{
    rs_seg_t items[RS_FOR_ITEMS_MAX];
    uint16_t count = 0U;
    const char *bp;
    uint16_t blen;
    rs_value_t v;
    char ibuf[RS_LINE_MAX];
    int rc;
    rc = rs_for_parse(rs, t, tn, items, &count, &bp, &blen);
    if (rc != RS_OK || idx >= count) {
        return rc;
    }
    if (items[idx].len >= RS_LINE_MAX) {
        rs_err0(rs->err, RS_ERR_LIMIT, "item too long");
        return RS_ERR_LIMIT;
    }
    memcpy(ibuf, items[idx].p, items[idx].len);
    ibuf[items[idx].len] = '\0';
    tn = rs_lex(ibuf, &rs->unit->toks);
    rc = rs_eval_tokens(rs, (const rs_tok_t *)vec_data(&rs->unit->toks),
                        tn, 0, &v);
    if (rc != RS_OK) {
        return rc;
    }
    if (bp != NULL) {
        rs_var_t *var = rs_var_alloc(rs->unit, bp, blen);
        if (var == NULL) {
            rs_err0(rs->err, RS_ERR_LIMIT, "too many variables");
            return RS_ERR_LIMIT;
        }
        rs_var_store(var, &v);
    }
    return RS_OK;
}

/* 隐式函数调用语句的实参解析在 EXPR 段内；rs_call_body 前向声明紧随其后 */

int rs_call_body(roshell_t *rs, const rs_fn_t *f,
                 const rs_value_t *args, rs_value_t *out);

/* 隐式函数调用语句：行首 WORD + '('，丢弃返回值（规格 §4.5） */
static int rs_stmt_implicit_call(roshell_t *rs, const rs_tok_t *t, int tn)
{
    rs_value_t args[RS_FUNC_ARGS_MAX];
    uint8_t argc = 0U;
    const rs_fn_t *f;
    rs_ps_t ps;
    int rc;
    ps.t = t;
    ps.n = tn;
    ps.pos = 1;
    ps.noeval = false;
    rc = rs_p_args(rs, &ps, args, &argc);
    if (rc != RS_OK) {
        return rc;
    }
    {
        const rs_func_t *m = rs_func_find(t[0].p, t[0].len);
        if (m != NULL) {
            rs_value_t discard;                 /* 隐式调用语句：丢弃返回值 */
            return rs_func_apply(rs, m, args, argc, &discard);
        }
    }
    {
        const rs_ext_fn_t *x = rs_ext_func_find(t[0].p, t[0].len);
        if (x != NULL) {
            rs_value_t discard;
            return rs_ext_func_apply(rs, x, args, argc, &discard);
        }
    }
    f = rs_find_func(rs->prog, t[0].p, t[0].len);
    if (f == NULL) {
        rs_err0(rs->err, RS_ERR_UNDEF_FUNC, "undefined function");
        return RS_ERR_UNDEF_FUNC;
    }
    if (argc != f->argc) {
        rs_err0(rs->err, RS_ERR_ARG_COUNT, "arg count mismatch");
        return RS_ERR_ARG_COUNT;
    }
    if ((uint32_t)rs->depth + 1U > RS_CALL_DEPTH) {
        rs_err0(rs->err, RS_ERR_STACK_OVERFLOW, "call stack overflow");
        return RS_ERR_STACK_OVERFLOW;
    }
    return rs_call_body(rs, f, args, NULL);
}


/* 函数体执行：私有变量表 + token 缓冲；返回字符串拷回 caller 临时槽
 * 参数：f 函数描述（start/args/argc），args 实参，out 可选返回值
 * 返回：RS_OK 或执行期错误码；资源不足返回 RS_ERR_RESOURCE/RS_ERR_LIMIT
 * 说明：为每次调用建立 child 执行单元，形参按名写入私有变量表后从
 *   f->start+1 开始执行；返回时恢复 caller 的 unit/depth。
 * 内存/并发：child 的 toks 向量与变量表在返回前释放，防止递归调用泄漏。
 * 边界：调用深度上限由调用方（rs_p_primary / rs_stmt_implicit_call）拦截；
 *   out 为 NULL 表示丢弃返回值。字符串返回值拷贝到 caller 临时槽，避免
 *   指向即将释放的 child 存储（易错点）。 */
int rs_call_body(roshell_t *rs, const rs_fn_t *f,
                 const rs_value_t *args, rs_value_t *out)
{
    rs_unit_t child;
    rs_unit_t *caller = rs->unit;
    uint8_t saved_depth = rs->depth;
    int rc;
    uint8_t i;
    memset(&child, 0, sizeof(child));
    if (vec_init(&child.toks, sizeof(rs_tok_t), RS_TOKEN_MAX) != 0) {
        rs_err0(rs->err, RS_ERR_RESOURCE, "out of memory");
        return RS_ERR_RESOURCE;
    }
    for (i = 0U; i < f->argc; i++) {
        rs_var_t *v = rs_var_alloc(&child, f->args[i],
                                   (uint16_t)strlen(f->args[i]));
        if (v == NULL) {
            rs_vars_release(&child);
            vec_deinit(&child.toks);
            rs_err0(rs->err, RS_ERR_LIMIT, "too many variables");
            return RS_ERR_LIMIT;
        }
        rs_var_store(v, &args[i]);
    }
    child.pc = (uint16_t)(f->start + 1U);
    child.in_func = true;
    rs->unit = &child;
    rs->depth = (uint8_t)(saved_depth + 1U);
    rc = rs_exec_unit(rs);
    rs->unit = caller;
    rs->depth = saved_depth;
    if (out != NULL) {
        *out = child.ret;
        if (rc != RS_OK) {
            out->type = RS_VAL_NONE;
        } else if (out->type == RS_VAL_STRING && caller != NULL) {
            out->s = rs_tmp(caller, out->s, out->slen, &out->slen);
        }
    }
    rs_vars_release(&child);
    vec_deinit(&child.toks);
    return rc;
}

/* 按行号 PC 解释执行一个执行单元（脚本 / 函数体）
 * 参数：rs 解释器实例（rs->unit 指定当前执行单元）
 * 返回：RS_OK 或首个错误码；读取失败返回 RS_ERR_NOT_FOUND
 * 说明：逐行 读取 -> 词法 -> 按 line_kind 分派，pc 默认先自增再处理；
 *   控制流通过 frames 栈与 pc 回跳实现，块结束 / return / break 改写 pc。
 * 状态机：if/elseif/else 用帧的 taken 记录是否已取支；while/for 用帧的
 *   start/idx/count 记录回跳与迭代进度；K_FUNCTION 行仅跳过。
 * 边界/易错点：depth 用于选择行缓冲槽（rs->lbuf[depth]），可避免递归执行
 *   时互相覆盖；K_END 在函数体内且无匹配块时视为函数正常返回；命令 hook
 *   返回值约定 hr>0 已处理、hr<0 出错。 */
int rs_exec_unit(roshell_t *rs)
{
    rs_unit_t *ctx = rs->unit;
    rs_prog_t *prog = rs->prog;
    rs_err_t *err = rs->err;
    int rc;
    while (!ctx->returned && ctx->pc < prog->line_count) {
        uint16_t ln = ctx->pc;
        uint8_t depth = (rs->depth <= RS_CALL_DEPTH) ? rs->depth : RS_CALL_DEPTH;
        const char *line = rs_prog_line(prog, ln, rs->lbuf[depth], RS_LINE_MAX);
        int tn;
        if (line == NULL) {
            rs_err0(err, RS_ERR_NOT_FOUND, "read failed");
            return RS_ERR_NOT_FOUND;
        }
        tn = rs_lex(line, &ctx->toks);
        const rs_tok_t *t = (const rs_tok_t *)vec_data(&ctx->toks);
        int kind;
        ctx->pc = (uint16_t)(ln + 1U);
        if (err != NULL) {
            err->line = (uint16_t)(ln + 1U);
        }
        if (t[0].type == RS_TOK_EOF) {
            continue;
        }
        if (t[0].type == RS_TOK_VAR) {
            rc = rs_stmt_assign(rs, t, tn);
            if (rc != RS_OK) {
                return rc;
            }
            continue;
        }
        kind = rs_line_kind(line);
        switch (kind) {
        case K_NONE:
            if (t[0].type == RS_TOK_WORD && rs_op(&t[1], "(")) {
                /* 隐式函数调用语句（规格 §4.5）：行首已登记函数名 + '(' */
                rc = rs_stmt_implicit_call(rs, t, tn);
                if (rc != RS_OK) {
                    return rc;
                }
                break;
            }
            if (t[0].type == RS_TOK_WORD) {
                /* 命令行（规格 §8 statement -> command）：交给命令 hook 分派 */
                int handled = 0;
                if (rs->cmd_hook != NULL) {
                    int cret = 0;
                    int hr = rs->cmd_hook(rs, line, &cret);
                    if (hr > 0) {
                        handled = 1;
                        if (cret != 0) {
                            rs_err0(err, cret, "command failed");
                            return cret;
                        }
                    } else if (hr < 0) {
                        rs_err0(err, hr, "command error");
                        return hr;
                    }
                }
                if (handled) {
                    break;
                }
                /* 不是命令：WORD 开头无 '(' 的行继续按表达式处理（true 等） */
            }
            {
                rs_value_t v;
                rc = rs_eval_tokens(rs, t, tn, 0, &v);
                if (rc == RS_ERR_PARSE) {
                    rs_err0(err, rc, "unknown statement");
                }
            }
            if (rc != RS_OK) {
                return rc;
            }
            break;
        case K_IF:
            {
                bool cond = false;
                rc = rs_eval_cond(rs, t, tn, 1, &cond);
                if (rc != RS_OK) {
                    return rc;
                }
                if (rs_frame_push(ctx, RS_BLK_IF, ln, prog->end_of[ln]) != 0) {
                    rs_err0(err, RS_ERR_LIMIT, "block nesting too deep");
                    return RS_ERR_LIMIT;
                }
                ctx->frames[ctx->depth - 1U].taken = cond;
                rs_if_advance(rs, ln);
            }
            break;
        case K_ELSEIF:
        case K_ELSE: {
            rs_frame_t *f;
            if (ctx->depth == 0U || ctx->frames[ctx->depth - 1U].type != RS_BLK_IF) {
                rs_err0(err, RS_ERR_BLOCK, "else without if");
                return RS_ERR_BLOCK;
            }
            f = &ctx->frames[ctx->depth - 1U];
            if (f->taken) {
                ctx->depth--;
                ctx->pc = (uint16_t)(f->end + 1U);
                break;
            }
            if (kind == K_ELSE) {
                f->taken = true;
                break;
            }
            rc = rs_eval_cond(rs, t, tn, 1, &f->taken);
            if (rc != RS_OK) {
                return rc;
            }
            rs_if_advance(rs, ln);
            break;
        }
        case K_END: {
            rs_frame_t *f;
            if (ctx->depth == 0U) {
                if (ctx->in_func) {
                    ctx->returned = true;
                    return RS_OK;
                }
                rs_err0(err, RS_ERR_BLOCK, "unmatched end");
                return RS_ERR_BLOCK;
            }
            f = &ctx->frames[ctx->depth - 1U];
            if (f->type == RS_BLK_IF) {
                ctx->depth--;
                ctx->pc = (uint16_t)(ln + 1U);
            } else if (f->type == RS_BLK_WHILE) {
                ctx->pc = f->start;
            } else {
                f->idx++;
                if (f->idx < f->count) {
                    ctx->pc = f->start;
                } else {
                    ctx->depth--;
                    ctx->pc = (uint16_t)(ln + 1U);
                }
            }
            break;
        }
        case K_FOR:
            {
                rs_frame_t *f;
                if (ctx->depth > 0U) {
                    f = &ctx->frames[ctx->depth - 1U];
                    if (f->type == RS_BLK_FOR && f->start == ln) {
                        rc = rs_for_step(rs, t, tn, f->idx);
                        if (rc != RS_OK) {
                            return rc;
                        }
                        ctx->pc = (uint16_t)(ln + 1U);
                        break;
                    }
                }
                {
                    rs_seg_t items[RS_FOR_ITEMS_MAX];
                    uint16_t count = 0U;
                    const char *bp;
                    uint16_t blen;
                    rc = rs_for_parse(rs, t, tn, items, &count, &bp, &blen);
                    if (rc != RS_OK) {
                        return rc;
                    }
                    if (rs_frame_push(ctx, RS_BLK_FOR, ln, prog->end_of[ln]) != 0) {
                        rs_err0(err, RS_ERR_LIMIT, "block nesting too deep");
                        return RS_ERR_LIMIT;
                    }
                    ctx->frames[ctx->depth - 1U].count = count;
                }
                rc = rs_for_step(rs, t, tn, 0U);
                if (rc != RS_OK) {
                    return rc;
                }
                ctx->pc = (uint16_t)(ln + 1U);
            }
            break;
        case K_WHILE:
            {
                bool cond = false;
                bool reentry = (ctx->depth > 0U &&
                                ctx->frames[ctx->depth - 1U].type == RS_BLK_WHILE &&
                                ctx->frames[ctx->depth - 1U].start == ln);
                rc = rs_eval_cond(rs, t, tn, 1, &cond);
                if (rc != RS_OK) {
                    return rc;
                }
                if (cond) {
                    if (!reentry &&
                        rs_frame_push(ctx, RS_BLK_WHILE, ln, prog->end_of[ln]) != 0) {
                        rs_err0(err, RS_ERR_LIMIT, "block nesting too deep");
                        return RS_ERR_LIMIT;
                    }
                } else {
                    if (reentry) {
                        ctx->depth--;
                    }
                    ctx->pc = (uint16_t)(prog->end_of[ln] + 1U);
                }
            }
            break;
        case K_BREAK: {
            int k = -1;
            uint8_t j;
            uint16_t be;
            for (j = ctx->depth; j > 0U; j--) {
                if (ctx->frames[j - 1U].type != RS_BLK_IF) {
                    k = (int)(j - 1U);
                    break;
                }
            }
            if (k < 0) {
                rs_err0(err, RS_ERR_PARSE, "break outside loop");
                return RS_ERR_PARSE;
            }
            be = ctx->frames[k].end;
            ctx->depth = (uint8_t)k;
            ctx->pc = (uint16_t)(be + 1U);
            break;
        }
        case K_FUNCTION:
            ctx->pc = (uint16_t)(prog->end_of[ln] + 1U);
            break;
        case K_RETURN:
            if (!ctx->in_func) {
                rs_err0(err, RS_ERR_PARSE, "return outside function");
                return RS_ERR_PARSE;
            }
            if (t[1].type != RS_TOK_EOF) {
                rc = rs_eval_tokens(rs, t, tn, 1, &ctx->ret);
                if (rc != RS_OK) {
                    return rc;
                }
            }
            ctx->returned = true;
            break;
        default:
            rs_err0(err, RS_ERR_PARSE, "unknown statement");
            return RS_ERR_PARSE;
        }
    }
    return RS_OK;
}
