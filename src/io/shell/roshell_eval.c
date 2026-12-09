/*
 * roshell_eval.c - roshell 表达式求值器（规格 §5）
 *
 * 变量表管理、值格式化与临时字符串槽、递归下降表达式解析求值
 * （字面量 / 变量 / 常量 / 内置与扩展函数调用 / 脚本函数调用 /
 * 算术、比较、逻辑）。
 */

#include "roshell.h"
#include "roshell_interp.h"
#include "roshell_func.h"
#include "ros.h"
#include "map.h"

#include <string.h>

/* IEEE754 正无穷（不依赖 math.h，避免常量除零告警）
 * 参数：neg 为真返回 -inf，否则返回 +inf
 * 返回：对应符号的无穷大 float
 * 说明：用 0x7F800000 位模式经 memcpy 构造，避免依赖 math.h 的 INFINITY
 *   宏；取负得到负无穷，行为依赖 IEEE754 浮点表示。 */
static float rs_inf(bool neg)
{
    uint32_t bits = 0x7F800000U;
    float v;
    memcpy(&v, &bits, sizeof(v));
    return neg ? -v : v;
}

/* ============================== 变量表（EXPR） ============================== */

/* 释放变量表中的值盒并 deinit
 * 参数：ctx 为执行单元；NULL 直接返回
 * 说明：遍历 map 逐个释放 rs_var_alloc 分配的 rs_var_t 堆对象，再
 *   map_deinit 释放表本身；用于脚本结束 / 函数返回时清理私有变量表。
 * 约束：调用后 ctx->vars 不可再使用，直到再次 rs_vars_ensure。 */
void rs_vars_release(rs_unit_t *ctx)
{
    map_iter_t it;
    map_item_t item;

    if (ctx == NULL) {
        return;
    }
    map_iter_begin(&ctx->vars, &it);
    while (map_iter_next(&it, &item)) {
        ros_mem_free(item.value);
    }
    map_deinit(&ctx->vars);
}

/* ============================== 变量表操作（EXPR） ============================== */

/* 变量表惰性初始化（首次分配变量时才建立跳表哨兵）
 * 参数：ctx 为执行单元
 * 返回：已初始化或 map_init 成功为 true，内存分配失败为 false
 * 说明：以 ctx->vars.head 是否为 NULL 判断未初始化，首次分配变量时才
 *   真正建表，避免空脚本也占用堆。 */
static bool rs_vars_ensure(rs_unit_t *ctx)
{
    if (ctx->vars.head != NULL) {
        return true;
    }
    return map_init(&ctx->vars) == 0;
}

/* 按名字查找变量
 * 参数：name/len 为变量名（不含 '$' 前缀，来自 token 内的 name+1/len-1）
 * 返回：命中返回 rs_var_t*，未命中或名字非法返回 NULL
 * 边界：len 为 0 或 >= RS_VAR_NAME_MAX 直接拒绝（不截断，避免歧义）；
 *   在栈上构造 NUL 结尾 key，长度上限由 RS_VAR_NAME_MAX 保证。
 * 注意：调用前变量表可能尚未初始化，map_get_ptr 对空表安全。 */
rs_var_t *rs_var_find(rs_unit_t *ctx, const char *name, uint16_t len)
{
    char key[RS_VAR_NAME_MAX];

    if (len == 0U || len >= RS_VAR_NAME_MAX) {
        return NULL;
    }
    memcpy(key, name, len);
    key[len] = '\0';
    return (rs_var_t *)map_get_ptr(&ctx->vars, key);
}

/* 查找或新建变量（调用方随后用 rs_var_store 赋值）
 * 参数：name/len 同 rs_var_find
 * 返回：已有或新建的 rs_var_t*；名字非法、表满、建表或内存失败返回 NULL
 * 边界：名字长度须 < RS_VAR_NAME_MAX；表大小上限 RS_VAR_MAX（满则拒绝，
 *   防止脚本无限膨胀内存）；已存在时直接返回旧对象、不清零其值。
 * 内存：新建对象用 ros_mem_calloc 清零，插入跳表失败时释放避免泄漏。 */
rs_var_t *rs_var_alloc(rs_unit_t *ctx, const char *name, uint16_t len)
{
    char key[RS_VAR_NAME_MAX];
    rs_var_t *v;

    if (len == 0U || len >= RS_VAR_NAME_MAX) {
        return NULL;
    }
    memcpy(key, name, len);
    key[len] = '\0';
    v = (rs_var_t *)map_get_ptr(&ctx->vars, key);
    if (v != NULL) {
        return v;
    }
    if (map_size(&ctx->vars) >= RS_VAR_MAX) {
        return NULL;                        /* 变量表满 */
    }
    if (!rs_vars_ensure(ctx)) {
        return NULL;
    }
    v = (rs_var_t *)ros_mem_calloc(1U, sizeof(*v));
    if (v == NULL) {
        return NULL;
    }
    if (!map_put(&ctx->vars, key, v)) {
        ros_mem_free(v);
        return NULL;
    }
    return v;
}

/* 把求值结果写入变量，按类型拷贝
 * 参数：v 为目标变量，val 为源值
 * 说明：INT/FLOAT/BOOL 拷标量；STRING 走 default 分支，用 memcpy 复制
 *   slen 字节并补 '\0'。
 * 边界/易错点：val->slen 必须 < sizeof(v->str)（RS_STR_MAX），由词法与
 *   拼接阶段已截断保证；此处不做长度校验，越界会破坏变量表。 */
void rs_var_store(rs_var_t *v, const rs_value_t *val)
{
    v->type = val->type;
    switch (val->type) {
    case RS_VAL_INT:   v->i = val->i; break;
    case RS_VAL_FLOAT: v->f = val->f; break;
    case RS_VAL_BOOL:  v->b = val->b; break;
    default:
        memcpy(v->str, val->s, val->slen);
        v->str[val->slen] = '\0';
        v->slen = val->slen;
        break;
    }
}

/* 临时字符串槽（ping-pong，供字面量 / 拼接 / 返回值拷贝）
 * 参数：src/len 为源串，out_len 回写实际拷贝长度
 * 返回：指向槽缓冲的指针（NUL 结尾）
 * 说明：RS_TMP_SLOTS 个槽轮转使用，避免相邻表达式互相覆盖；len >=
 *   RS_STR_MAX 时截断到 RS_STR_MAX-1。
 * 易错点：返回指针只在未再次轮回到同一槽前有效，不能长期保存或跨多次
 *   rs_tmp 调用复用；多槽只是缓解而非彻底消除覆盖。 */
const char *rs_tmp(rs_unit_t *ctx, const char *src, uint16_t len,
                          uint16_t *out_len)
{
    char *buf = ctx->sbuf[ctx->sflip];
    ctx->sflip = (uint8_t)((ctx->sflip + 1U) % RS_TMP_SLOTS);
    if (len >= RS_STR_MAX) {
        len = RS_STR_MAX - 1U;
    }
    memcpy(buf, src, len);
    buf[len] = '\0';
    *out_len = len;
    return buf;
}

/* 判断值是否为数值（INT 或 FLOAT）
 * 参数：v 为待判定值
 * 返回：数值类型为 true，其他（BOOL/STRING/NONE）为 false
 * 说明：供算术/比较做类型前置校验，避免对非数值做浮点转换。 */
static bool rs_val_is_num(const rs_value_t *v)
{
    return v->type == RS_VAL_INT || v->type == RS_VAL_FLOAT;
}

/* 取值的浮点表示
 * 参数：v 为数值（调用方须先经 rs_val_is_num 校验）
 * 返回：FLOAT 原值或 INT 转换后的 float
 * 注意：INT 转 float 存在精度损失（>2^24 时），仅用于混合运算路径。 */
static float rs_val_fnum(const rs_value_t *v)
{
    return v->type == RS_VAL_FLOAT ? v->f : (float)v->i;
}

/* 手工十进制格式化有符号整数（不依赖 printf）
 * 参数：v 待格式化值，buf/cap 输出缓冲及容量
 * 返回：写入字符数（不含结尾 '\0'）
 * 说明：先倒序写入 tmp 再反转；负数用 int64 取绝对值，避免 INT32_MIN
 *   取负溢出（(uint32_t)(-(int64_t)v)）。
 * 边界：cap 不足时按剩余空间截断，始终保证 buf[o]='\0'。 */
static uint16_t rs_fmt_int(int32_t v, char *buf, uint16_t cap)
{
    char tmp[12];
    uint16_t k = 0U;
    uint16_t o = 0U;
    uint32_t u;
    if (v < 0) {
        buf[o++] = '-';
        u = (uint32_t)(-(int64_t)v);
    } else {
        u = (uint32_t)v;
    }
    if (u == 0U) {
        tmp[k++] = '0';
    }
    while (u > 0U) {
        tmp[k++] = (char)('0' + (int)(u % 10U));
        u /= 10U;
    }
    while (k > 0U && o + 1U < cap) {
        buf[o++] = tmp[--k];
    }
    buf[o] = '\0';
    return o;
}

/* 值 -> 字符串形式（拼接与字符串值格式化用）
 * 参数：v 待格式化值，buf/cap 输出缓冲及容量（cap 须 > 0）
 * 返回：写入长度（不含 '\0'）
 * 说明：BOOL 输出 true/false；INT 复用 rs_fmt_int；FLOAT 对 nan/±inf 特判，
 *   否则整数部分 + 最多 4 位小数并去掉尾零与孤立小数点；STRING 直接拷贝。
 * 边界：所有分支都按 cap 截断并补 '\0'；浮点 0 的小数部分会退化为整数形式。 */
static uint16_t rs_fmt_value(const rs_value_t *v, char *buf, uint16_t cap)
{
    uint16_t o = 0U;
    buf[0] = '\0';
    switch (v->type) {
    case RS_VAL_BOOL: {
        const char *s = v->b ? "true" : "false";
        uint16_t n = (uint16_t)strlen(s);
        if (n >= cap) {
            n = (uint16_t)(cap - 1U);
        }
        memcpy(buf, s, n);
        buf[n] = '\0';
        return n;
    }
    case RS_VAL_INT:
        return rs_fmt_int(v->i, buf, cap);
    case RS_VAL_FLOAT: {
        float f = v->f;
        int32_t ip;
        if (f != f) {
            strncpy(buf, "nan", cap);
            buf[cap - 1U] = '\0';
            return (uint16_t)strlen(buf);
        }
        if (f == rs_inf(false)) {
            strncpy(buf, "inf", cap);
            buf[cap - 1U] = '\0';
            return 3U;
        }
        if (f == rs_inf(true)) {
            strncpy(buf, "-inf", cap);
            buf[cap - 1U] = '\0';
            return 4U;
        }
        if (f < 0.0f) {
            buf[o++] = '-';
            f = -f;
        }
        ip = (int32_t)f;
        if ((float)ip == f) {
            o += rs_fmt_int(ip, buf + o, (uint16_t)(cap - o));
            return o;
        }
        o += rs_fmt_int(ip, buf + o, (uint16_t)(cap - o));
        if (o + 1U < cap) {
            buf[o++] = '.';
        }
        {
            float fr = f - (float)ip;
            int d;
            for (d = 0; d < 4 && o + 1U < cap; d++) {
                int fd;
                fr *= 10.0f;
                fd = (int)fr;
                fr -= (float)fd;
                buf[o++] = (char)('0' + fd);
            }
            while (o > 0U && buf[o - 1U] == '0') {
                o--;
            }
            if (o > 0U && buf[o - 1U] == '.') {
                o--;
            }
        }
        buf[o] = '\0';
        return o;
    }
    default: {                              /* STRING */
        uint16_t n = v->slen;
        if (n >= cap) {
            n = (uint16_t)(cap - 1U);
        }
        memcpy(buf, v->s, n);
        buf[n] = '\0';
        return n;
    }
    }
}

/* ============================== 表达式解析（EXPR） ============================== */

static int rs_p_expr(roshell_t *rs, rs_ps_t *ps, rs_value_t *out);

/* 记录类型错误并返回统一错误码
 * 参数：rs 解释器实例，msg 错误描述
 * 返回：RS_ERR_TYPE
 * 说明：供多处类型校验复用，保证错误码与错误信息一致。 */
int rs_type_err(roshell_t *rs, const char *msg)
{
    rs_err0(rs->err, RS_ERR_TYPE, msg);
    return RS_ERR_TYPE;
}

/* 记录解析错误并返回统一错误码
 * 参数：rs 解释器实例，msg 错误描述
 * 返回：RS_ERR_PARSE
 * 说明：与 rs_type_err 对称，供语法/结构错误复用。 */
static int rs_parse_err(roshell_t *rs, const char *msg)
{
    rs_err0(rs->err, RS_ERR_PARSE, msg);
    return RS_ERR_PARSE;
}

/* ============================== 内置函数调用（MATH） ============================== */
/*
 * 内置函数表与常量表定义在 rs_func.c（rs_func_find / rs_const_find），
 * 此处仅保留求值器侧的调用封装；扩展注册表数据在 rs_func.c。
 */

/* 调用内置函数：校验实参个数；numeric 表项（math 函数）要求实参均为数值，
 * 系统函数（tick/uptime/time/date/empty）自行处理实参类型。结果写回 out
 * 参数：m 函数表项，args/argc 实参，out 结果（调用前被清零）
 * 返回：成功 RS_OK；个数不符 RS_ERR_ARG_COUNT；类型不符 RS_ERR_TYPE
 * 说明：fn 原型固定为 void(rs,args,out)，结果通过 out 回传。 */
int rs_func_apply(roshell_t *rs, const rs_func_t *m,
                         const rs_value_t *args, uint8_t argc, rs_value_t *out)
{
    uint8_t i;

    if (argc != m->argc) {
        rs_err0(rs->err, RS_ERR_ARG_COUNT, "arg count mismatch");
        return RS_ERR_ARG_COUNT;
    }
    if (m->numeric) {
        for (i = 0U; i < argc; i++) {
            if (!rs_val_is_num(&args[i])) {
                return rs_type_err(rs, "math needs numbers");
            }
        }
    }
    memset(out, 0, sizeof(*out));
    m->fn(rs, args, out);
    return RS_OK;
}

/* 调用扩展函数：rs_value_t 实参转 rs_arg_t 值传递（BOOL 以 0/1 整数
 * 传入，字符串实参拒绝），返回值仅接受 INT / FLOAT / BOOL
 * 参数：x 扩展表项，args/argc 实参，out 结果（调用前清零）
 * 返回：成功 RS_OK；个数不符 RS_ERR_ARG_COUNT；实参/返回值类型非法 RS_ERR_TYPE
 * 说明：扩展接口不支持字符串，字符串实参直接判类型错误。 */
int rs_ext_func_apply(roshell_t *rs, const rs_ext_fn_t *x,
                             const rs_value_t *args, uint8_t argc, rs_value_t *out)
{
    rs_arg_t in[RS_FUNC_ARGS_MAX];
    rs_arg_t r;
    uint8_t i;

    if (argc != x->argc) {
        rs_err0(rs->err, RS_ERR_ARG_COUNT, "arg count mismatch");
        return RS_ERR_ARG_COUNT;
    }
    for (i = 0U; i < argc; i++) {
        memset(&in[i], 0, sizeof(in[i]));
        switch (args[i].type) {
        case RS_VAL_INT:
            in[i].type = RS_ARG_INT;
            in[i].i = args[i].i;
            break;
        case RS_VAL_FLOAT:
            in[i].type = RS_ARG_FLOAT;
            in[i].f = args[i].f;
            break;
        case RS_VAL_BOOL:
            in[i].type = RS_ARG_INT;
            in[i].i = args[i].b ? 1 : 0;
            break;
        default:
            return rs_type_err(rs, "extension function needs numbers");
        }
    }
    r = x->fn(rs, in, (uint32_t)argc);
    memset(out, 0, sizeof(*out));
    switch (r.type) {
    case RS_ARG_INT:
        out->type = RS_VAL_INT;
        out->i = r.i;
        return RS_OK;
    case RS_ARG_FLOAT:
        out->type = RS_VAL_FLOAT;
        out->f = r.f;
        return RS_OK;
    case RS_ARG_BOOL:
        out->type = RS_VAL_BOOL;
        out->b = r.b;
        return RS_OK;
    default:
        return rs_type_err(rs, "extension function bad return");
    }
}

/* 数值比较：-1 / 0 / 1
 * 参数：a/b 为数值，res 回写比较结果
 * 说明：两操作数均为 INT 时走整数比较，避免大整数转 float 丢精度；
 *   否则统一转 float 比较。NaN 比较结果按 C 语义为 0（既不小于也不大于）。 */
static void rs_cmp_num(const rs_value_t *a, const rs_value_t *b, int *res)
{
    if (a->type == RS_VAL_INT && b->type == RS_VAL_INT) {
        *res = (a->i < b->i) ? -1 : ((a->i > b->i) ? 1 : 0);
    } else {
        float x = rs_val_fnum(a);
        float y = rs_val_fnum(b);
        *res = (x < y) ? -1 : ((x > y) ? 1 : 0);
    }
}

/* 二元运算（逻辑/关系相等/关系大小/加减/取模）
 * 参数：op 运算符 token，a/b 左右操作数，out 结果
 * 返回：成功 RS_OK；类型不符 RS_ERR_TYPE；除零 RS_ERR_DIV_ZERO；
 *   字符串超长 RS_ERR_LIMIT；未知运算 RS_ERR_PARSE
 * 说明：调用方常以 rs_binop(op, out, &b, out) 复用缓冲，故先把 a/b 快照
 *   到局部再清零 out，避免写 out 破坏仍在使用的操作数（易错点）。
 * 语义：&&/|| 要求两侧 BOOL；==/!= 支持同类型数值/BOOL/字符串（字符串
 *   比较长度与内容）；<=/>=、< > 仅数值；+ 在任一侧为字符串时做拼接。 */
static int rs_binop(roshell_t *rs, const rs_tok_t *op, const rs_value_t *a,
                    const rs_value_t *b, rs_value_t *out)
{
    char c0 = op->p[0];
    rs_value_t va;
    rs_value_t vb;
    /* 调用方常以 rs_binop(op, out, &b, out) 传参：先快照再清零 out */
    va = *a;
    vb = *b;
    a = &va;
    b = &vb;
    memset(out, 0, sizeof(*out));
    if (op->len == 2U) {
        if (c0 == '&' || c0 == '|') {
            if (a->type != RS_VAL_BOOL || b->type != RS_VAL_BOOL) {
                return rs_type_err(rs, "logical operands must be boolean");
            }
            out->type = RS_VAL_BOOL;
            out->b = (c0 == '&') ? (a->b && b->b) : (a->b || b->b);
            return RS_OK;
        }
        if (c0 == '+' || c0 == '-') {
            return rs_parse_err(rs, "unknown statement");
        }
        /* == != <= >= */
        if (c0 == '=' || c0 == '!') {
            bool eq;
            if (a->type == RS_VAL_STRING || b->type == RS_VAL_STRING) {
                eq = (a->type == RS_VAL_STRING && b->type == RS_VAL_STRING &&
                      a->slen == b->slen &&
                      memcmp(a->s, b->s, a->slen) == 0);
            } else if (a->type == RS_VAL_BOOL || b->type == RS_VAL_BOOL) {
                if (a->type != RS_VAL_BOOL || b->type != RS_VAL_BOOL) {
                    return rs_type_err(rs, "type mismatch");
                }
                eq = (a->b == b->b);
            } else {
                int r;
                rs_cmp_num(a, b, &r);
                eq = (r == 0);
            }
            out->type = RS_VAL_BOOL;
            out->b = (c0 == '=') ? eq : !eq;
            return RS_OK;
        }
        /* <= >= */
        {
            int r;
            if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
                return rs_type_err(rs, "comparison needs numbers");
            }
            rs_cmp_num(a, b, &r);
            out->type = RS_VAL_BOOL;
            out->b = (c0 == '<') ? (r <= 0) : (r >= 0);
            return RS_OK;
        }
    }
    switch (c0) {
    case '<': case '>': {
        int r;
        if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
            return rs_type_err(rs, "comparison needs numbers");
        }
        rs_cmp_num(a, b, &r);
        out->type = RS_VAL_BOOL;
        out->b = (c0 == '<') ? (r < 0) : (r > 0);
        return RS_OK;
    }
    case '+':
        if (a->type == RS_VAL_STRING || b->type == RS_VAL_STRING) {
            char fa[RS_STR_MAX];
            char fb[RS_STR_MAX];
            char cat[RS_STR_MAX * 2];
            uint16_t la = rs_fmt_value(a, fa, sizeof(fa));
            uint16_t lb = rs_fmt_value(b, fb, sizeof(fb));
            uint16_t len;
            if ((uint32_t)la + lb >= RS_STR_MAX) {
                rs_err0(rs->err, RS_ERR_LIMIT, "string too long");
                return RS_ERR_LIMIT;
            }
            memcpy(cat, fa, la);
            memcpy(cat + la, fb, lb);
            len = (uint16_t)(la + lb);
            out->type = RS_VAL_STRING;
            out->s = rs_tmp(rs->unit, cat, len, &out->slen);
            return RS_OK;
        }
        if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
            return rs_type_err(rs, "type mismatch");
        }
        break;
    case '-':
        if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
            return rs_type_err(rs, "type mismatch");
        }
        break;
    case '*': case '/':
        if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
            return rs_type_err(rs, "type mismatch");
        }
        break;
    case '%':
        if (a->type != RS_VAL_INT || b->type != RS_VAL_INT) {
            return rs_type_err(rs, "type mismatch");
        }
        if (b->i == 0) {
            rs_err0(rs->err, RS_ERR_DIV_ZERO, "modulo by zero");
            return RS_ERR_DIV_ZERO;
        }
        out->type = RS_VAL_INT;
        out->i = a->i % b->i;
        return RS_OK;
    default:
        return rs_parse_err(rs, "unknown statement");
    }
    /* 加 / 减 */
    if (a->type == RS_VAL_INT && b->type == RS_VAL_INT) {
        out->type = RS_VAL_INT;
        out->i = (c0 == '+') ? (a->i + b->i) : (a->i - b->i);
        return RS_OK;
    }
    out->type = RS_VAL_FLOAT;
    out->f = (c0 == '+') ? (rs_val_fnum(a) + rs_val_fnum(b))
                         : (rs_val_fnum(a) - rs_val_fnum(b));
    return RS_OK;
}

/* 乘 / 除（/ 单独处理：整除与除零 inf）
 * 参数/返回：同 rs_binop；'%' 转交 rs_binop，类型不符返回 RS_ERR_TYPE
 * 说明：同样先快照操作数再清零 out，支持 rs_mulop(op,out,&b,out) 别名调用。
 * 语义：整数 '*' 为整数乘、'/' 为整除；除零按规格 §3.2 产出 ±inf 浮点
 *   而非报错（符号取被除数），因此结果为 FLOAT 类型（易错点）。 */
static int rs_mulop(roshell_t *rs, const rs_tok_t *op, const rs_value_t *a,
                    const rs_value_t *b, rs_value_t *out)
{
    char c0 = op->p[0];
    rs_value_t va;
    rs_value_t vb;
    if (c0 == '%') {
        return rs_binop(rs, op, a, b, out);
    }
    if (!rs_val_is_num(a) || !rs_val_is_num(b)) {
        return rs_type_err(rs, "type mismatch");
    }
    /* 调用方常以 rs_mulop(op, out, &b, out) 传参：先快照再清零 out */
    va = *a;
    vb = *b;
    a = &va;
    b = &vb;
    memset(out, 0, sizeof(*out));
    if (c0 == '*') {
        if (a->type == RS_VAL_INT && b->type == RS_VAL_INT) {
            out->type = RS_VAL_INT;
            out->i = a->i * b->i;
        } else {
            out->type = RS_VAL_FLOAT;
            out->f = rs_val_fnum(a) * rs_val_fnum(b);
        }
        return RS_OK;
    }
    /* '/'：除零 -> 浮点 ±inf（规格 §3.2） */
    if (a->type == RS_VAL_INT && b->type == RS_VAL_INT) {
        if (b->i == 0) {
            out->type = RS_VAL_FLOAT;
            out->f = rs_inf(a->i < 0);
            return RS_OK;
        }
        out->type = RS_VAL_INT;
        out->i = a->i / b->i;
        return RS_OK;
    }
    if (rs_val_fnum(b) == 0.0f) {
        out->type = RS_VAL_FLOAT;
        out->f = rs_inf(rs_val_fnum(a) < 0.0f);
        return RS_OK;
    }
    out->type = RS_VAL_FLOAT;
    out->f = rs_val_fnum(a) / rs_val_fnum(b);
    return RS_OK;
}

/* 解析基本项：字面量/变量/常量/函数调用/括号表达式
 * 参数：ps 解析状态（pos 指向当前 token），out 结果
 * 返回：RS_OK 或首个错误码
 * 说明：数值/字符串/变量会前进 pos；函数调用的查找优先级为 内置 ->
 *   扩展 -> 脚本函数，脚本调用前检查调用深度防栈溢出。
 * 边界：noeval 模式（逻辑短路）下只做语法前进、返回 INT 占位，不执行
 *   变量查找/函数调用，因此短路分支的副作用不会发生。
 * 易错点：字符串未闭合或超长返回 RS_ERR_PARSE；裸标识符既非函数也非
 *   常量时报 unknown statement。 */
static int rs_p_primary(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    const rs_tok_t *t = &ps->t[ps->pos];
    memset(out, 0, sizeof(*out));
    switch (t->type) {
    case RS_TOK_NUMBER:
        ps->pos++;
        if (t->is_float) {
            out->type = RS_VAL_FLOAT;
            out->f = t->fval;
        } else {
            out->type = RS_VAL_INT;
            out->i = t->ival;
        }
        return RS_OK;
    case RS_TOK_STRING: {
        char sb[RS_STR_MAX];
        uint16_t len;
        ps->pos++;
        if (ps->noeval) {
            out->type = RS_VAL_INT;
            return RS_OK;
        }
        if (t->len > RS_STR_MAX + 1U) {
            return rs_parse_err(rs, "string too long");
        }
        if (!rs_str_unescape(t, sb, sizeof(sb), &len)) {
            return rs_parse_err(rs, "unclosed string");
        }
        out->type = RS_VAL_STRING;
        out->s = rs_tmp(rs->unit, sb, len, &out->slen);
        return RS_OK;
    }
    case RS_TOK_VAR: {
        rs_var_t *v;
        ps->pos++;
        if (ps->noeval) {
            out->type = RS_VAL_INT;
        } else {
            v = rs_var_find(rs->unit, t->p + 1, (uint16_t)(t->len - 1U));
            if (v == NULL) {
                rs_err0(rs->err, RS_ERR_UNDEF_VAR, "undefined variable");
                return RS_ERR_UNDEF_VAR;
            }
            out->type = v->type;
            out->i = v->i;
            out->f = v->f;
            out->b = v->b;
            out->s = v->str;
            out->slen = v->slen;
        }
        /* 后缀 ++ / --：先取值后加减 */
        if (rs_op(&ps->t[ps->pos], "++") || rs_op(&ps->t[ps->pos], "--")) {
            bool inc = (ps->t[ps->pos].p[0] == '+');
            ps->pos++;
            if (!ps->noeval) {
                if (out->type != RS_VAL_INT && out->type != RS_VAL_FLOAT) {
                    return rs_type_err(rs, "type mismatch");
                }
                v = rs_var_find(rs->unit, t->p + 1, (uint16_t)(t->len - 1U));
                if (v == NULL) {
                    rs_err0(rs->err, RS_ERR_UNDEF_VAR, "undefined variable");
                    return RS_ERR_UNDEF_VAR;
                }
                if (v->type == RS_VAL_INT) {
                    v->i += inc ? 1 : -1;
                } else {
                    v->f += inc ? 1.0f : -1.0f;
                }
            }
        }
        return RS_OK;
    }
    case RS_TOK_WORD:
        if (rs_kw(t, "true") || rs_kw(t, "false")) {
            out->type = RS_VAL_BOOL;
            out->b = rs_kw(t, "true");
            ps->pos++;
            return RS_OK;
        }
        if (rs_op(&ps->t[ps->pos + 1], "(")) {
            rs_value_t args[RS_FUNC_ARGS_MAX];
            uint8_t argc = 0;
            const rs_fn_t *f;
            const rs_ext_fn_t *x;
            int rc;
            const rs_func_t *m;

            /* 查找优先级：内置函数 -> 扩展函数 -> 脚本函数
             * （内置 / 扩展名在登记期已被拒绝，此处仅按序分派） */
            m = rs_func_find(t->p, t->len);
            x = (m != NULL) ? NULL : rs_ext_func_find(t->p, t->len);
            f = (m != NULL || x != NULL) ? NULL
                                         : rs_find_func(rs->prog, t->p, t->len);
            ps->pos++;
            rc = rs_p_args(rs, ps, args, &argc);
            if (rc != RS_OK) {
                return rc;
            }
            if (ps->noeval) {
                out->type = RS_VAL_INT;
                return RS_OK;
            }
            if (m != NULL) {
                return rs_func_apply(rs, m, args, argc, out);
            }
            if (x != NULL) {
                return rs_ext_func_apply(rs, x, args, argc, out);
            }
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
            return rs_call_body(rs, f, args, out);
        }
        /* 裸标识符：内置常量 -> 扩展常量（$x 变量为另一空间，不在此查找） */
        {
            float cv;

            if (rs_find_const_num(t->p, t->len, &cv)) {
                out->type = RS_VAL_FLOAT;
                out->f = cv;
                ps->pos++;
                return RS_OK;
            }
        }
        return rs_parse_err(rs, "unknown statement");
    case RS_TOK_OP:
        if (rs_op(t, "(")) {
            int rc;
            ps->pos++;
            rc = rs_p_expr(rs, ps, out);
            if (rc != RS_OK) {
                return rc;
            }
            if (!rs_op(&ps->t[ps->pos], ")")) {
                return rs_parse_err(rs, "missing )");
            }
            ps->pos++;
            return RS_OK;
        }
        return rs_parse_err(rs, "unknown statement");
    default:
        return rs_parse_err(rs, "unknown statement");
    }
}

/* 解析一元运算：! / 负号 / 前置 ++ --
 * 参数：ps.pos 指向运算符或基本项，out 结果
 * 返回：RS_OK 或错误码
 * 说明：'!' 仅接受 BOOL；一元 '-' 仅接受数值，直接取负；前置 ++/-- 必须
 *   紧跟变量 token，且变量须为 INT/FLOAT。
 * 边界：noeval 时只做语法前进，不修改变量值；"-" 要求单字符以区分 "--"。 */
static int rs_p_unary(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    const rs_tok_t *t = &ps->t[ps->pos];
    if (rs_op(t, "!")) {
        int rc;
        ps->pos++;
        rc = rs_p_unary(rs, ps, out);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            return RS_OK;
        }
        if (out->type != RS_VAL_BOOL) {
            return rs_type_err(rs, "! needs boolean");
        }
        out->b = !out->b;
        return RS_OK;
    }
    if (rs_op(t, "-") && t->len == 1U) {
        int rc;
        ps->pos++;
        rc = rs_p_unary(rs, ps, out);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            return RS_OK;
        }
        if (!rs_val_is_num(out)) {
            return rs_type_err(rs, "type mismatch");
        }
        if (out->type == RS_VAL_INT) {
            out->i = -out->i;
        } else {
            out->f = -out->f;
        }
        return RS_OK;
    }
    if (rs_op(t, "++") || rs_op(t, "--")) {
        bool inc = (t->p[0] == '+');
        const rs_tok_t *vt;
        rs_var_t *v;
        ps->pos++;
        vt = &ps->t[ps->pos];
        if (vt->type != RS_TOK_VAR) {
            return rs_parse_err(rs, "++/-- needs variable");
        }
        ps->pos++;
        if (ps->noeval) {
            memset(out, 0, sizeof(*out));
            out->type = RS_VAL_INT;
            return RS_OK;
        }
        v = rs_var_find(rs->unit, vt->p + 1, (uint16_t)(vt->len - 1U));
        if (v == NULL) {
            rs_err0(rs->err, RS_ERR_UNDEF_VAR, "undefined variable");
            return RS_ERR_UNDEF_VAR;
        }
        if (v->type != RS_VAL_INT && v->type != RS_VAL_FLOAT) {
            return rs_type_err(rs, "type mismatch");
        }
        if (v->type == RS_VAL_INT) {
            v->i += inc ? 1 : -1;
            out->type = RS_VAL_INT;
            out->i = v->i;
        } else {
            v->f += inc ? 1.0f : -1.0f;
            out->type = RS_VAL_FLOAT;
            out->f = v->f;
        }
        return RS_OK;
    }
    return rs_p_primary(rs, ps, out);
}

/* 解析乘除模层（左结合循环）
 * 参数：out 累加结果
 * 返回：RS_OK 或错误码
 * 说明：循环消耗连续的 * / %，每次把右侧结果算入 out；noeval 时仅前进。
 *   优先级：一元 > 乘除模。 */
static int rs_p_mul(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_unary(rs, ps, out);
    while (rc == RS_OK && ps->t[ps->pos].type == RS_TOK_OP &&
           (ps->t[ps->pos].p[0] == '*' || ps->t[ps->pos].p[0] == '/' ||
            ps->t[ps->pos].p[0] == '%') && ps->t[ps->pos].len == 1U) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        rc = rs_p_unary(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_mulop(rs, op, out, &b, out);
    }
    return rc;
}

/* 解析加减层（左结合循环）
 * 参数：out 累加结果
 * 返回：RS_OK 或错误码
 * 说明：'+' 可能触发字符串拼接（见 rs_binop）；仅接受单字符 +/-，
 *   "++"/"--" 已在一元层处理。 */
static int rs_p_add(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_mul(rs, ps, out);
    while (rc == RS_OK && ps->t[ps->pos].type == RS_TOK_OP &&
           (ps->t[ps->pos].p[0] == '+' || ps->t[ps->pos].p[0] == '-') &&
           ps->t[ps->pos].len == 1U) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        rc = rs_p_mul(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_binop(rs, op, out, &b, out);
    }
    return rc;
}

/* 解析关系层 < <= > >=（左结合）
 * 参数：out 结果
 * 返回：RS_OK 或错误码
 * 说明：仅数值参与比较，结果为 BOOL；优先级低于加减、高于相等。
 * 注意：C 风格链式比较在本实现按左结合逐次求值，不保证数学含义。 */
static int rs_p_rel(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_add(rs, ps, out);
    /* < <= > >=（规格 §3.2 关系运算） */
    while (rc == RS_OK && ps->t[ps->pos].type == RS_TOK_OP &&
           (ps->t[ps->pos].p[0] == '<' || ps->t[ps->pos].p[0] == '>') &&
           ps->t[ps->pos].len <= 2U) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        rc = rs_p_add(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_binop(rs, op, out, &b, out);
    }
    return rc;
}

/* 解析相等层 == !=（左结合）
 * 参数：out 结果
 * 返回：RS_OK 或错误码
 * 说明：支持数值/BOOL/字符串同类型比较，结果 BOOL；两侧类型不兼容时报错。
 *   等价性规则集中在 rs_binop 的 '='/'!' 分支。 */
static int rs_p_eq(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_rel(rs, ps, out);
    while (rc == RS_OK && ps->t[ps->pos].type == RS_TOK_OP &&
           (ps->t[ps->pos].p[0] == '=' || ps->t[ps->pos].p[0] == '!') &&
           ps->t[ps->pos].len == 2U) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        rc = rs_p_rel(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_binop(rs, op, out, &b, out);
    }
    return rc;
}

/* 解析逻辑与 &&（左结合，带短路）
 * 参数：out 结果
 * 返回：RS_OK 或错误码
 * 说明：左侧已为 false BOOL 时置 ps->noeval 只解析右侧语法、不执行副作用，
 *   保持 out 为 false（短路）。noeval 是全局解析态，嵌套时须成对恢复。
 * 易错点：短路仅对 BOOL false 生效；非 BOOL 左值会照常求值并最终类型报错。 */
static int rs_p_and(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_eq(rs, ps, out);
    while (rc == RS_OK && rs_op(&ps->t[ps->pos], "&&")) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        if (!ps->noeval && out->type == RS_VAL_BOOL && !out->b) {
            rs_value_t dummy;
            ps->noeval = true;
            rc = rs_p_eq(rs, ps, &dummy);
            ps->noeval = false;
            if (rc != RS_OK) {
                return rc;
            }
            continue;                       /* 短路：保持 false */
        }
        rc = rs_p_eq(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_binop(rs, op, out, &b, out);
    }
    return rc;
}

/* 解析逻辑或 ||（左结合，带短路）
 * 参数：out 结果
 * 返回：RS_OK 或错误码
 * 说明：左侧已为 true BOOL 时短路，右侧仅做语法解析不执行；与 rs_p_and
 *   共用 ps->noeval 机制。
 * 优先级：|| 最低，向下依次 &&、相等、关系、加减、乘除、一元。 */
static int rs_p_or(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    rs_value_t b;
    int rc = rs_p_and(rs, ps, out);
    while (rc == RS_OK && rs_op(&ps->t[ps->pos], "||")) {
        const rs_tok_t *op = &ps->t[ps->pos];
        ps->pos++;
        if (!ps->noeval && out->type == RS_VAL_BOOL && out->b) {
            rs_value_t dummy;
            ps->noeval = true;
            rc = rs_p_and(rs, ps, &dummy);
            ps->noeval = false;
            if (rc != RS_OK) {
                return rc;
            }
            continue;
        }
        rc = rs_p_and(rs, ps, &b);
        if (rc != RS_OK) {
            return rc;
        }
        if (ps->noeval) {
            continue;
        }
        rc = rs_binop(rs, op, out, &b, out);
    }
    return rc;
}

/* 表达式入口：从最低优先级（逻辑或）开始递归下降
 * 参数：ps 解析状态，out 结果
 * 返回：RS_OK 或错误码
 * 说明：纯转发到 rs_p_or，形成完整优先级链的单一入口，便于后续扩展。 */
static int rs_p_expr(roshell_t *rs, rs_ps_t *ps, rs_value_t *out)
{
    return rs_p_or(rs, ps, out);
}

/* 实参列表：ps->pos 指向 '('
 * 参数：args 输出数组（容量 RS_FUNC_ARGS_MAX），argc 回写个数
 * 返回：RS_OK；实参过多 RS_ERR_LIMIT；语法错误 RS_ERR_PARSE 或求值错误
 * 说明：进入时跳过 '('，空参直接吃掉 ')'；否则循环 expr (, expr)* ')'。
 * 边界：实参个数达到 RS_FUNC_ARGS_MAX 立即报错，防止越界写 args。 */
int rs_p_args(roshell_t *rs, rs_ps_t *ps, rs_value_t *args, uint8_t *argc)
{
    int rc;
    *argc = 0;
    ps->pos++;
    if (rs_op(&ps->t[ps->pos], ")")) {
        ps->pos++;
        return RS_OK;
    }
    for (;;) {
        if (*argc >= RS_FUNC_ARGS_MAX) {
            return rs_err0(rs->err, RS_ERR_LIMIT, "too many arguments"),
                   RS_ERR_LIMIT;
        }
        rc = rs_p_expr(rs, ps, &args[*argc]);
        if (rc != RS_OK) {
            return rc;
        }
        (*argc)++;
        if (rs_op(&ps->t[ps->pos], ",")) {
            ps->pos++;
            continue;
        }
        if (rs_op(&ps->t[ps->pos], ")")) {
            ps->pos++;
            return RS_OK;
        }
        return rs_parse_err(rs, "bad argument list");
    }
}

/* 求值 toks[start..] 并要求全部消费
 * 参数：toks/n 为 token 数组及个数（含 EOF），start 起始下标，out 结果
 * 返回：RS_OK 或错误码；语法未耗尽 RS_ERR_PARSE
 * 说明：构造局部解析状态，noeval 初值 false；要求最终 pos 恰好停在
 *   EOF（n-1），否则视为多余 token 的语法错误。
 * 约束：token 数组生命周期须覆盖本次调用；函数不持有状态。 */
int rs_eval_tokens(roshell_t *rs, const rs_tok_t *toks, int n, int start,
                          rs_value_t *out)
{
    rs_ps_t ps;
    int rc;
    ps.t = toks;
    ps.n = n;
    ps.pos = start;
    ps.noeval = false;
    rc = rs_p_expr(rs, &ps, out);
    if (rc != RS_OK) {
        return rc;
    }
    if (ps.pos != n - 1) {
        return rs_parse_err(rs, "syntax error");
    }
    return RS_OK;
}

/* 求值条件表达式并要求结果为布尔
 * 参数：t/tn 为 token 数组，start 条件起始下标，out 回写 true/false
 * 返回：RS_OK；结果非 BOOL 返回 RS_ERR_TYPE；其余透传 rs_eval_tokens
 * 说明：if/while/elseif 共用；严格要求布尔类型，不做数值真值化（易错点：
 *   如 "if 1" 会报类型错误）。 */
int rs_eval_cond(roshell_t *rs, const rs_tok_t *t, int tn, int start,
                        bool *out)
{
    rs_value_t v;
    int rc = rs_eval_tokens(rs, t, tn, start, &v);
    if (rc != RS_OK) {
        return rc;
    }
    if (v.type != RS_VAL_BOOL) {
        return rs_type_err(rs, "condition must be boolean");
    }
    *out = v.b;
    return RS_OK;
}

