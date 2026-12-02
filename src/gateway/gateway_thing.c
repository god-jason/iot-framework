/*
 * gateway_thing.c - 物模型全局池（map: model_id -> gateway_model_t*）+ 属性解码
 *
 * 模型内容用 vec_t 动态存放（pollers / props），设备只持有指针；
 * 同一 model_id 只解析一份，refs 归零时从池中删除。
 */

#include "gateway_thing.h"
#include "gateway.h"

#include "ros.h"
#include "strconv.h"
#include "strings.h"
#include "map.h"
#include "var.h"
#include "var_json.h"
#include "struct_flatten.h"

#ifdef FS_ENABLE
#include "vfs.h"
#endif

#include <string.h>

/* 全局模型池（单例） */
static map_t s_models;
static bool s_models_ready;

static void models_ensure(void)
{
    if (!s_models_ready) {
        (void)map_init(&s_models);
        s_models_ready = true;
    }
}

/* ============================== 基础解析 ============================== */

/* "123" / "0x7B" / "H0012" / "I3"（前缀只表示寄存器类型，这里忽略） */
static int parse_addr(const char *s, uint16_t *out)
{
    uint32_t v = 0U;

    s = str_skip_ws(s);
    if (s == NULL) {
        return -1;
    }
    if (*s == 'H' || *s == 'h' || *s == 'I' || *s == 'i' ||
        *s == 'C' || *s == 'c' || *s == 'D' || *s == 'd') {
        s++;
    }
    if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
        if (*s == '\0') {
            return -1;
        }
        while (*s != '\0') {
            uint32_t d;
            char c = *s++;

            if (c >= '0' && c <= '9') {
                d = (uint32_t)(c - '0');
            } else if (c >= 'a' && c <= 'f') {
                d = (uint32_t)(c - 'a') + 10U;
            } else if (c >= 'A' && c <= 'F') {
                d = (uint32_t)(c - 'A') + 10U;
            } else {
                return -1;
            }
            v = v * 16U + d;
            if (v > 0xFFFFU) {
                return -1;
            }
        }
    } else if (!strconv_to_uint(s, &v) || v > 0xFFFFU) {
        return -1;
    }
    *out = (uint16_t)v;
    return 0;
}

static uint8_t parse_reg(const char *s)
{
    if (s == NULL) {
        return GATEWAY_REG_HOLDING;
    }
    if (str_icmp(s, "coil")) {
        return GATEWAY_REG_COIL;
    }
    if (str_icmp(s, "discrete_input") || str_icmp(s, "discrete")) {
        return GATEWAY_REG_DISCRETE;
    }
    if (str_icmp(s, "input_register") || str_icmp(s, "input")) {
        return GATEWAY_REG_INPUT;
    }
    return GATEWAY_REG_HOLDING;
}

static uint8_t parse_fmt(const char *s)
{
    if (s == NULL) {
        return GATEWAY_FMT_U16;
    }
    if (str_icmp(s, "int16")) {
        return GATEWAY_FMT_I16;
    }
    if (str_icmp(s, "uint32")) {
        return GATEWAY_FMT_U32;
    }
    if (str_icmp(s, "int32")) {
        return GATEWAY_FMT_I32;
    }
    if (str_icmp(s, "float32") || str_icmp(s, "float")) {
        return GATEWAY_FMT_F32;
    }
    if (str_icmp(s, "float64") || str_icmp(s, "double")) {
        return GATEWAY_FMT_F64;
    }
    if (str_icmp(s, "uint8")) {
        return GATEWAY_FMT_U8;
    }
    if (str_icmp(s, "int8")) {
        return GATEWAY_FMT_I8;
    }
    if (str_icmp(s, "bcd")) {
        return GATEWAY_FMT_BCD;
    }
    return GATEWAY_FMT_U16;
}

uint16_t gateway_thing_fmt_regs(uint8_t fmt)
{
    switch (fmt) {
    case GATEWAY_FMT_U32:
    case GATEWAY_FMT_I32:
    case GATEWAY_FMT_F32:
        return 2U;
    case GATEWAY_FMT_F64:
        return 4U;
    default:
        return 1U;
    }
}

/* ============================== 轮询器自动生成 ============================== */

/* 属性占用的地址宽度：线圈/离散输入按 1 位，寄存器按 format 推导 */
static uint16_t prop_span(const gateway_property_t *p)
{
    if (p->reg == GATEWAY_REG_COIL || p->reg == GATEWAY_REG_DISCRETE) {
        return 1U;
    }
    return gateway_thing_fmt_regs(p->fmt);
}

/* 属性是否已落在某个 poller 的区间内；返回下标，-1 表示未覆盖 */
static int poller_cover(const gateway_model_t *m, uint8_t reg, uint16_t addr,
                        uint16_t span)
{
    uint32_t i;

    for (i = 0U; i < vec_size(&m->pollers); i++) {
        const gateway_poller_t *p =
            (const gateway_poller_t *)vec_at(&m->pollers, i);

        if (p->reg == reg && addr >= p->addr &&
            (uint32_t)addr + span <= (uint32_t)p->addr + p->len) {
            return (int)i;
        }
    }
    return -1;
}

/* 排序辅助：按 (寄存器类型首次出现顺序, address) 升序 */
typedef struct {
    uint16_t idx;              /* props 下标 */
    uint8_t  reg;
    uint8_t  rank;             /* 寄存器类型的首次出现次序 */
    uint16_t addr;
    uint16_t span;
} poller_order_t;

/*
 * 生成读请求（pollers）：
 *   1) 属性按（寄存器类型首次出现次序, address）升序，保证不同类型的
 *      地址不会混进同一个读请求；
 *   2) 同一寄存器类型内贪心合并：与当前区间地址相邻（空隙 <=
 *      GATEWAY_POLLER_GAP）且合并后不超过 GATEWAY_MAX_REGS 就并入；
 *   3) 回填每个属性的 poller 下标。
 * 模型里已声明的 pollers 优先保留：属性先归属已声明区间，
 * 其余（未覆盖的）再按上面的规则补新的。
 */
static int build_pollers(gateway_model_t *m)
{
    uint32_t n = vec_size(&m->def.props);
    uint32_t i;
    uint32_t j;
    poller_order_t *ord;
    int cur = -1;
    int rc = GATEWAY_OK;

    if (n == 0U) {
        return GATEWAY_OK;
    }
    ord = (poller_order_t *)ros_mem_malloc(n * sizeof(*ord));
    if (ord == NULL) {
        return GATEWAY_ERR_IO;
    }

    for (i = 0U; i < n; i++) {
        gateway_property_t *p = (gateway_property_t *)vec_at(&m->def.props, i);
        uint8_t regs[8];
        uint8_t nreg = 0U;
        uint32_t k;

        p->poller = 0xFFFFU;                   /* 未分配 */
        ord[i].idx = (uint16_t)i;
        ord[i].reg = p->reg;
        ord[i].addr = p->addr;
        ord[i].span = prop_span(p);

        /* 寄存器类型按"首次出现"排序：保证不同类型不会混在一个读请求里，
         * 同时保持模型里声明的先后次序 */
        for (k = 0U; k < nreg; k++) {
            if (regs[k] == p->reg) {
                break;
            }
        }
        if (k == nreg && nreg < (uint8_t)(sizeof(regs) / sizeof(regs[0]))) {
            regs[nreg++] = p->reg;
        }
        ord[i].rank = (uint8_t)k;
    }

    /* 插入排序（属性数很少，避免引入 qsort 依赖） */
    for (i = 1U; i < n; i++) {
        poller_order_t key = ord[i];

        j = i;
        while (j > 0U && (ord[j - 1U].rank > key.rank ||
                          (ord[j - 1U].rank == key.rank &&
                           ord[j - 1U].addr > key.addr))) {
            ord[j] = ord[j - 1U];
            j--;
        }
        ord[j] = key;
    }

    /* 已声明区间：先做归属 */
    if (vec_size(&m->pollers) > 0U) {
        for (i = 0U; i < n; i++) {
            gateway_property_t *p =
                (gateway_property_t *)vec_at(&m->def.props, ord[i].idx);
            int pi = poller_cover(m, ord[i].reg, ord[i].addr, ord[i].span);

            if (pi >= 0) {
                p->poller = (uint16_t)pi;
            }
        }
    }

    /* 贪心合并 / 新建 */
    for (i = 0U; i < n; i++) {
        gateway_property_t *p =
            (gateway_property_t *)vec_at(&m->def.props, ord[i].idx);
        gateway_poller_t *pl;

        if (p->poller != 0xFFFFU) {
            cur = (int)p->poller;
            continue;
        }
        if (cur >= 0) {
            pl = (gateway_poller_t *)vec_at(&m->pollers, (uint32_t)cur);
            if (pl != NULL && pl->reg == ord[i].reg) {
                uint32_t end = (uint32_t)pl->addr + pl->len;
                uint32_t stop = (uint32_t)ord[i].addr + ord[i].span;

                if (ord[i].addr >= pl->addr && stop <= end) {
                    p->poller = (uint16_t)cur;              /* 已被覆盖 */
                    continue;
                }
                if (ord[i].addr >= pl->addr &&
                    (uint32_t)ord[i].addr <= end + GATEWAY_POLLER_GAP &&
                    stop - pl->addr <= GATEWAY_MAX_REGS) {
                    pl->len = (uint16_t)(stop - pl->addr);  /* 向右扩展 */
                    p->poller = (uint16_t)cur;
                    continue;
                }
            }
        }

        {
            gateway_poller_t np;

            np.reg = ord[i].reg;
            np.addr = ord[i].addr;
            np.len = ord[i].span;
            if (np.len == 0U || np.len > GATEWAY_MAX_REGS) {
                rc = GATEWAY_ERR_LIMIT;
                break;
            }
            if (vec_push(&m->pollers, &np) != 0) {
                rc = GATEWAY_ERR_LIMIT;
                break;
            }
            cur = (int)(vec_size(&m->pollers) - 1U);
            p->poller = (uint16_t)cur;
        }
    }

    ros_mem_free(ord);
    return rc;
}

/* ============================== 模型池 ============================== */

static gateway_model_t *gateway_model_find_impl(const char *model_id)
{
    models_ensure();
    if (model_id == NULL) {
        return NULL;
    }
    return (gateway_model_t *)map_get_ptr(&s_models, model_id);
}

gateway_model_t * gateway_model_find(const char *model_id)
{
    return gateway_model_find_impl(model_id);
}

static uint32_t gateway_model_count_impl(void)
{
    models_ensure();
    return map_size(&s_models);
}

uint32_t gateway_model_count(void)
{
    return gateway_model_count_impl();
}

static void model_free(void *p)
{
    gateway_model_t *m = (gateway_model_t *)p;

    if (m == NULL) {
        return;
    }
    STRUCT_FREE(gateway_model_def_t, &m->def);
    vec_deinit(&m->pollers);
    ros_mem_free(m);
}

static void gateway_model_release_impl(gateway_model_t *model)
{
    if (model == NULL) {
        return;
    }
    if (model->def.refs > 0U) {
        model->def.refs--;
    }
    if (model->def.refs == 0U) {
        /* map_remove 只删节点，模型本体由这里释放 */
        (void)map_remove(&s_models, model->def.id);
        model_free(model);
    }
}

void gateway_model_release(gateway_model_t *model)
{
    gateway_model_release_impl(model);
}

static void gateway_model_reset_impl(void)
{
    map_iter_t it;
    map_item_t item;

    models_ensure();
    map_iter_begin(&s_models, &it);
    while (map_iter_next(&it, &item)) {
        model_free(item.value);
    }
    map_deinit(&s_models);
    (void)map_init(&s_models);
}

void gateway_model_reset(void)
{
    gateway_model_reset_impl();
}

/* ============================== 模型解析 ============================== */

static double v_num(const var_t *v, double def)
{
    if (v == NULL) {
        return def;
    }
    switch (v->type) {
    case VAR_BOOL:
        return v->value.b ? 1.0 : 0.0;
    case VAR_INT8:
        return (double)v->value.i8;
    case VAR_UINT8:
        return (double)v->value.u8;
    case VAR_INT16:
        return (double)v->value.i16;
    case VAR_UINT16:
        return (double)v->value.u16;
    case VAR_INT32:
        return (double)v->value.i32;
    case VAR_UINT32:
        return (double)v->value.u32;
    case VAR_INT64:
        return (double)v->value.i64;
    case VAR_UINT64:
        return (double)v->value.u64;
    case VAR_FLOAT32:
        return (double)v->value.f32;
    case VAR_FLOAT64:
        return v->value.f64;
    default:
        return def;
    }
}

static const char *v_obj_str(const var_t *obj, const char *key)
{
    const var_t *v = var_object_get(obj, key);

    return (v != NULL && v->type == VAR_STRING) ? v->value.s : NULL;
}

static double v_obj_num(const var_t *obj, const char *key, double def)
{
    return v_num(var_object_get(obj, key), def);
}

static bool v_obj_bool(const var_t *obj, const char *key, bool def)
{
    const var_t *v = var_object_get(obj, key);

    if (v != NULL && v->type == VAR_BOOL) {
        return v->value.b;
    }
    if (v != NULL && (v->type == VAR_INT32 || v->type == VAR_FLOAT32)) {
        return v_num(v, 0.0) != 0.0;
    }
    return def;
}

static uint32_t v_len(const var_t *arr)
{
    return (arr != NULL && arr->type == VAR_ARRAY) ? var_array_size(arr) : 0U;
}

static const var_t *v_at(const var_t *arr, uint32_t i)
{
    return (arr != NULL && arr->type == VAR_ARRAY) ? var_array_get(arr, i) : NULL;
}

static gateway_model_t *gateway_model_from_var_impl(const char *product_id, const var_t *root)
{
    const var_t *props;
    gateway_model_t *m;
    uint32_t i;

    if (product_id == NULL || root == NULL) {
        return NULL;
    }
    models_ensure();

    m = gateway_model_find(product_id);
    if (m == NULL) {
        m = (gateway_model_t *)ros_mem_calloc(1U, sizeof(gateway_model_t));
        if (m == NULL) {
            return NULL;
        }
        str_copy(m->def.id, sizeof(m->def.id), product_id);
        if (vec_init(&m->pollers, sizeof(gateway_poller_t), 4U) != 0 ||
            vec_init(&m->def.props, sizeof(gateway_property_t), 8U) != 0) {
            model_free(m);
            return NULL;
        }
        if (!map_put(&s_models, product_id, m)) {
            model_free(m);
            return NULL;
        }
    } else {
        /* 重新解析：保留 refs，清空旧内容 */
        vec_clear(&m->pollers);
        vec_clear(&m->def.props);
    }

    {
        const char *p = v_obj_str(root, "protocol");

        str_copy(m->def.protocol, sizeof(m->def.protocol),
                 (p != NULL) ? p : "modbus");
    }

    props = var_object_get(root, "properties");
    for (i = 0U; i < v_len(props); i++) {
        const var_t *it = v_at(props, i);
        gateway_property_t pr;
        const char *key = v_obj_str(it, "key");
        uint16_t addr = 0U;

        if (key == NULL || key[0] == '\0') {
            continue;
        }
        memset(&pr, 0, sizeof(pr));
        str_copy(pr.key, sizeof(pr.key), key);
        pr.reg = parse_reg(v_obj_str(it, "register"));
        (void)parse_addr(v_obj_str(it, "address"), &addr);
        pr.addr = addr;
        pr.fmt = parse_fmt(v_obj_str(it, "format"));
        pr.le = v_obj_bool(it, "little_endian", false);
        pr.rate = (float)v_obj_num(it, "rate", 1.0);
        if (pr.rate == 0.0f) {
            pr.rate = 1.0f;
        }
        pr.correct = (float)v_obj_num(it, "correct", 0.0);
        pr.bit = (uint8_t)v_obj_num(it, "bit", 0);
        pr.precision = (uint8_t)v_obj_num(it, "precision", 0);
        if (pr.precision > 6U) {
            pr.precision = 6U;
        }
        if (var_object_get(it, "min") != NULL &&
            var_object_get(it, "max") != NULL) {
            pr.min = (float)v_obj_num(it, "min", 0.0);
            pr.max = (float)v_obj_num(it, "max", 0.0);
            pr.has_range = (pr.min < pr.max);
        }

        pr.poller = 0xFFFFU;               /* build_pollers() 统一分配 */
        if (vec_push(&m->def.props, &pr) != 0) {
            break;
        }
    }

    /* 生成/补全读请求：显式 pollers 优先，未覆盖的按地址贪心合并 */
    (void)build_pollers(m);

    return m;
}

gateway_model_t * gateway_model_from_var(const char *product_id, const var_t *root)
{
    return gateway_model_from_var_impl(product_id, root);
}

/* ============================== 属性解码 ============================== */

static float decode_bcd(uint16_t r)
{
    float v = 0.0f;

    v += (float)((r >> 12) & 0x0FU) * 1000.0f;
    v += (float)((r >> 8) & 0x0FU) * 100.0f;
    v += (float)((r >> 4) & 0x0FU) * 10.0f;
    v += (float)(r & 0x0FU);
    return v;
}

int gateway_point_decode(const gateway_property_t *prop, const gateway_poller_t *poller,
                    const uint16_t *regs, uint16_t nregs, float *out)
{
    uint16_t off;
    uint16_t need;
    uint32_t u32 = 0U;
    float v;
    uint16_t u16;

    if (prop == NULL || poller == NULL || regs == NULL || out == NULL) {
        return -1;
    }
    if (prop->addr < poller->addr) {
        return -1;
    }
    off = (uint16_t)(prop->addr - poller->addr);
    need = gateway_thing_fmt_regs(prop->fmt);
    if ((uint32_t)off + need > nregs) {
        return -1;
    }

    switch (prop->fmt) {
    case GATEWAY_FMT_U16:
    case GATEWAY_FMT_U8:
        u16 = regs[off];
        if (prop->le) {
            u16 = (uint16_t)((u16 >> 8) | (u16 << 8));
        }
        v = (float)u16;
        break;
    case GATEWAY_FMT_I16:
    case GATEWAY_FMT_I8:
        u16 = regs[off];
        if (prop->le) {
            u16 = (uint16_t)((u16 >> 8) | (u16 << 8));
        }
        v = (float)(int16_t)u16;
        break;
    case GATEWAY_FMT_BCD:
        v = decode_bcd(regs[off]);
        break;
    case GATEWAY_FMT_U32:
    case GATEWAY_FMT_I32:
    case GATEWAY_FMT_F32: {
        uint16_t a = regs[off];
        uint16_t b = regs[off + 1U];

        u32 = prop->le ? (((uint32_t)b << 16) | a) : (((uint32_t)a << 16) | b);
        if (prop->fmt == GATEWAY_FMT_F32) {
            memcpy(&v, &u32, sizeof(v));
        } else if (prop->fmt == GATEWAY_FMT_I32) {
            v = (float)(int32_t)u32;
        } else {
            v = (float)u32;
        }
        break;
    }
    case GATEWAY_FMT_F64: {
        uint64_t u64;
        double d;

        if (prop->le) {
            u64 = ((uint64_t)regs[off] << 48) |
                  ((uint64_t)regs[off + 1U] << 32) |
                  ((uint64_t)regs[off + 2U] << 16) | (uint64_t)regs[off + 3U];
        } else {
            u64 = ((uint64_t)regs[off + 3U] << 48) |
                  ((uint64_t)regs[off + 2U] << 32) |
                  ((uint64_t)regs[off + 1U] << 16) | (uint64_t)regs[off];
        }
        memcpy(&d, &u64, sizeof(d));
        v = (float)d;
        break;
    }
    default:
        return -2;
    }

    if (prop->bit >= 1U) {
        uint32_t raw = (prop->fmt == GATEWAY_FMT_U32 || prop->fmt == GATEWAY_FMT_I32 ||
                        prop->fmt == GATEWAY_FMT_F32)
                           ? u32
                           : (uint32_t)regs[off];

        *out = (float)((raw >> (prop->bit - 1U)) & 1U);
        return 0;
    }

    *out = v * prop->rate + prop->correct;
    return 0;
}

/* ============================== JSON 文本 / 文件 ============================== */

gateway_model_t *gateway_model_from_json_text(const char *product_id,
                                              const char *text)
{
    char *arena;
    var_t root;
    gateway_model_t *m;

    if (product_id == NULL || text == NULL) {
        return NULL;
    }
    /* var_from_json_ex 的字符串全部落在 arena，模型建好后即可释放 */
    arena = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (arena == NULL) {
        return NULL;
    }
    var_init(&root);
    if (!var_from_json_ex(text, &root, arena, GATEWAY_JSON_MAX)) {
        ros_mem_free(arena);
        return NULL;
    }
    m = gateway_model_from_var(product_id, &root);
    var_free(&root);
    ros_mem_free(arena);
    return m;
}

gateway_model_t *gateway_model_from_json_file(const char *product_id,
                                              const char *path)
{
#ifdef FS_ENABLE
    char *buf;
    vfs_file_t f;
    uint32_t total = 0U;
    gateway_model_t *m = NULL;

    if (product_id == NULL || path == NULL) {
        return NULL;
    }
    buf = (char *)ros_mem_malloc(GATEWAY_JSON_MAX);
    if (buf == NULL) {
        return NULL;
    }
    memset(&f, 0, sizeof(f));
    if (vfs_open(path, FS_O_RDONLY, &f) != FS_OK) {
        ros_mem_free(buf);
        return NULL;
    }
    while (total + 1U < GATEWAY_JSON_MAX) {
        int32_t n = vfs_read(&f, buf + total, GATEWAY_JSON_MAX - 1U - total);

        if (n <= 0) {
            break;
        }
        total += (uint32_t)n;
    }
    (void)vfs_close(&f);
    /* 读满缓冲区视为文件过大（可能被截断），不尝试解析 */
    if (total > 0U && total + 1U < GATEWAY_JSON_MAX) {
        buf[total] = '\0';
        m = gateway_model_from_json_text(product_id, buf);
    }
    ros_mem_free(buf);
    return m;
#else
    (void)product_id;
    (void)path;
    return NULL;
#endif
}

/* ============================== 二进制扁平数据 ============================== */

int gateway_model_flatten_size(const gateway_model_t *model, uint32_t *size)
{
    if (model == NULL || size == NULL) {
        return ST_ERR_PARAM;
    }
    return struct_flatten_size(gateway_model_def_t_desc(), &model->def, size);
}

int gateway_model_flatten(const gateway_model_t *model, void *buf, uint32_t cap)
{
    if (model == NULL || buf == NULL) {
        return ST_ERR_PARAM;
    }
    return struct_flatten(gateway_model_def_t_desc(), &model->def, buf, cap);
}

gateway_model_t *gateway_model_from_flatten(const char *product_id,
                                            const void *buf, uint32_t len)
{
    gateway_model_t tmp;
    gateway_model_t *m;
    uint8_t refs;
    int rc;

    if (product_id == NULL || product_id[0] == '\0' ||
        buf == NULL || len == 0U) {
        return NULL;
    }
    memset(&tmp, 0, sizeof(tmp));
    rc = struct_unflatten(gateway_model_def_t_desc(), &tmp.def, buf, len);
    if (rc != (int)len) {
        STRUCT_FREE(gateway_model_def_t, &tmp.def);
        return NULL;
    }

    /* 运行时字段不采用持久化数据：id 由调用方指定，refs 从池中继承 */
    str_copy(tmp.def.id, sizeof(tmp.def.id), product_id);
    tmp.def.refs = 0U;
    if (tmp.def.protocol[0] == '\0') {
        str_copy(tmp.def.protocol, sizeof(tmp.def.protocol), "modbus");
    }

    /* pollers 不持久化：按属性表重新计算 */
    if (vec_init(&tmp.pollers, sizeof(gateway_poller_t), 4U) != 0) {
        STRUCT_FREE(gateway_model_def_t, &tmp.def);
        return NULL;
    }
    if (build_pollers(&tmp) != GATEWAY_OK) {
        vec_deinit(&tmp.pollers);
        STRUCT_FREE(gateway_model_def_t, &tmp.def);
        return NULL;
    }

    m = gateway_model_find(product_id);
    if (m != NULL) {
        /* 复用原对象，避免已绑定设备持有失效指针 */
        refs = m->def.refs;
        STRUCT_FREE(gateway_model_def_t, &m->def);
        vec_deinit(&m->pollers);
        *m = tmp;
        m->def.refs = refs;
        return m;
    }

    m = (gateway_model_t *)ros_mem_malloc(sizeof(*m));
    if (m == NULL) {
        vec_deinit(&tmp.pollers);
        STRUCT_FREE(gateway_model_def_t, &tmp.def);
        return NULL;
    }
    *m = tmp;
    if (!map_put(&s_models, m->def.id, m)) {
        vec_deinit(&m->pollers);
        STRUCT_FREE(gateway_model_def_t, &m->def);
        ros_mem_free(m);
        return NULL;
    }
    return m;
}
