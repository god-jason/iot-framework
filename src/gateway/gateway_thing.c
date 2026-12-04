/*
 * gateway_thing.c - 网关侧物模型全局池（map: model_id -> gateway_model_t*）
 *
 * 模型定义与寄存器编解码在 src/thing；本文件只负责：
 *   - 模型池（同 id 共享、引用计数、释放）；
 *   - 由属性表计算读取块（pollers）；
 *   - JSON 文本 / 文件 / 扁平二进制三条加载路径的网关封装。
 */

#include "gateway_thing.h"
#include "modbus_decode.h"
#include "gateway.h"

#include "ros.h"
#include "strings.h"
#include "map.h"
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

/* ============================== 轮询器自动生成 ============================== */

/* 属性占用的地址宽度：线圈/离散输入按 1 位，寄存器按 format 推导 */
static uint16_t prop_span(const thing_property_t *p)
{
    if (p->register_type == THING_REG_COIL ||
        p->register_type == THING_REG_DISCRETE) {
        return 1U;
    }
    return modbus_fmt_regs(p->format);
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
    uint32_t n = vec_size(&m->def.properties);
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
        thing_property_t *p = (thing_property_t *)vec_at(&m->def.properties, i);
        uint8_t regs[8];
        uint8_t nreg = 0U;
        uint32_t k;

        p->poller = 0xFFFFU;                   /* 未分配 */
        ord[i].idx = (uint16_t)i;
        ord[i].reg = p->register_type;
        ord[i].addr = p->address;
        ord[i].span = prop_span(p);

        /* 寄存器类型按"首次出现"排序：保证不同类型不会混在一个读请求里，
         * 同时保持模型里声明的先后次序 */
        for (k = 0U; k < nreg; k++) {
            if (regs[k] == p->register_type) {
                break;
            }
        }
        if (k == nreg && nreg < (uint8_t)(sizeof(regs) / sizeof(regs[0]))) {
            regs[nreg++] = p->register_type;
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
            thing_property_t *p =
                (thing_property_t *)vec_at(&m->def.properties, ord[i].idx);
            int pi = poller_cover(m, ord[i].reg, ord[i].addr, ord[i].span);

            if (pi >= 0) {
                p->poller = (uint16_t)pi;
            }
        }
    }

    /* 贪心合并 / 新建 */
    for (i = 0U; i < n; i++) {
        thing_property_t *p =
            (thing_property_t *)vec_at(&m->def.properties, ord[i].idx);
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
    STRUCT_FREE(thing_model_t, &m->def);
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

/* 新建模型并登记到池；def 保持清零，由 thing 模块解析后填充 */
static gateway_model_t *gateway_model_new(const char *product_id)
{
    gateway_model_t *m;

    models_ensure();
    m = (gateway_model_t *)ros_mem_calloc(1U, sizeof(gateway_model_t));
    if (m == NULL) {
        return NULL;
    }
    if (vec_init(&m->pollers, sizeof(gateway_poller_t), 4U) != 0) {
        ros_mem_free(m);
        return NULL;
    }
    if (!map_put(&s_models, product_id, m)) {
        vec_deinit(&m->pollers);
        ros_mem_free(m);
        return NULL;
    }
    return m;
}

/* 池中查找或新建；created 返回是否本次新建 */
static gateway_model_t *gateway_model_get(const char *product_id, bool *created)
{
    gateway_model_t *m = gateway_model_find(product_id);

    *created = false;
    if (m != NULL) {
        vec_clear(&m->pollers);
        return m;
    }
    m = gateway_model_new(product_id);
    if (m != NULL) {
        *created = true;
    }
    return m;
}

/* 解析失败时丢弃本次新建的模型（已存在的模型保留空定义） */
static void gateway_model_discard(const char *product_id, gateway_model_t *m)
{
    if (m == NULL) {
        return;
    }
    (void)map_remove(&s_models, product_id);
    model_free(m);
}

/* var_t 路径：序列化为 JSON 文本后复用文本加载（模型只解析一次，开销可忽略） */
static gateway_model_t *gateway_model_from_var_impl(const char *product_id, const var_t *root)
{
    char *text;
    gateway_model_t *m;

    if (product_id == NULL || root == NULL) {
        return NULL;
    }
    text = var_to_json(root);
    if (text == NULL) {
        return NULL;
    }
    m = gateway_model_from_json_text(product_id, text);
    var_free_json(text);
    return m;
}

gateway_model_t * gateway_model_from_var(const char *product_id, const var_t *root)
{
    return gateway_model_from_var_impl(product_id, root);
}

/* ============================== JSON 文本 / 文件 ============================== */

gateway_model_t *gateway_model_from_json_text(const char *product_id,
                                              const char *text)
{
    gateway_model_t *m;
    uint8_t refs;
    bool created;

    if (product_id == NULL || text == NULL) {
        return NULL;
    }
    m = gateway_model_get(product_id, &created);
    if (m == NULL) {
        return NULL;
    }
    refs = m->def.refs;                  /* 重新解析保留引用计数 */
    if (thing_model_from_json_text(&m->def, product_id, text) != 0) {
        if (created) {
            gateway_model_discard(product_id, m);
        } else {
            m->def.refs = refs;
        }
        return NULL;
    }
    m->def.refs = refs;
    (void)build_pollers(m);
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
    return struct_flatten_size(thing_model_t_desc(), &model->def, size);
}

int gateway_model_flatten(const gateway_model_t *model, void *buf, uint32_t cap)
{
    if (model == NULL || buf == NULL) {
        return ST_ERR_PARAM;
    }
    return struct_flatten(thing_model_t_desc(), &model->def, buf, cap);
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
    rc = struct_unflatten(thing_model_t_desc(), &tmp.def, buf, len);
    if (rc != (int)len) {
        STRUCT_FREE(thing_model_t, &tmp.def);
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
        STRUCT_FREE(thing_model_t, &tmp.def);
        return NULL;
    }
    if (build_pollers(&tmp) != GATEWAY_OK) {
        vec_deinit(&tmp.pollers);
        STRUCT_FREE(thing_model_t, &tmp.def);
        return NULL;
    }

    m = gateway_model_find(product_id);
    if (m != NULL) {
        /* 复用原对象，避免已绑定设备持有失效指针 */
        refs = m->def.refs;
        STRUCT_FREE(thing_model_t, &m->def);
        vec_deinit(&m->pollers);
        *m = tmp;
        m->def.refs = refs;
        return m;
    }

    m = (gateway_model_t *)ros_mem_malloc(sizeof(*m));
    if (m == NULL) {
        vec_deinit(&tmp.pollers);
        STRUCT_FREE(thing_model_t, &tmp.def);
        return NULL;
    }
    *m = tmp;
    if (!map_put(&s_models, m->def.id, m)) {
        vec_deinit(&m->pollers);
        STRUCT_FREE(thing_model_t, &m->def);
        ros_mem_free(m);
        return NULL;
    }
    return m;
}
