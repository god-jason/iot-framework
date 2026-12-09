/*
 * ros_mem.c - 内核统一内存接口 + TLSF 风格堆分配器
 *
 * 堆实现与内核记账已整合在本文件：
 *   - 应用启动时调用 ros_mem_init() 绑定外部内存池，未初始化前分配返回 NULL；
 *   - 堆采用首次适配 + 两级位图索引（FL/SL），分配/释放接近 O(1)；
 *   - 块头记录物理前块指针，释放时与前后空闲块合并，减少碎片；
 *   - 每个已分配块可挂一个辅助指针，用于记录所属任务。
 *
 * 任务统计（ROS_USE_MEM_STATS）：
 *   - 分配时把当前任务指针（ros_current_task）写入块辅助字段；
 *   - 释放/realloc 时直接通过该指针更新任务 mem_used / mem_peak；
 *   - 非任务上下文（NULL）计入 untracked，不查任务注册表。
 */
#include "ros_config.h"
#include "ros.h"
#include "common.h"
#include "ros_mem.h"

#include <string.h>

/* ============================== 任务统计 ============================== */

#if ROS_USE_MEM_STATS

/* “非任务上下文”分配量与全局已用/峰值 */
static uint32_t s_used_untracked;
static uint32_t s_used_total;
static uint32_t s_peak_total;

/* 记账：task 为 NULL 记入未归属，否则直接记到任务控制块 */
static void ros_mem_account_add(ros_task_t *task, uint32_t size)
{
    if (size == 0U) {
        return;
    }
    ros_port_critical_enter();
    s_used_total += size;
    if (s_used_total > s_peak_total) {
        s_peak_total = s_used_total;
    }
    if (task == NULL) {
        s_used_untracked += size;
    } else {
        task->mem_used += size;
        if (task->mem_used > task->mem_peak) {
            task->mem_peak = task->mem_used;
        }
    }
    ros_port_critical_exit();
}

static void ros_mem_account_sub(ros_task_t *task, uint32_t size)
{
    if (size == 0U) {
        return;
    }
    ros_port_critical_enter();
    s_used_total = (s_used_total >= size) ? (s_used_total - size) : 0U;
    if (task == NULL) {
        s_used_untracked = (s_used_untracked >= size)
            ? (s_used_untracked - size) : 0U;
    } else {
        task->mem_used = (task->mem_used >= size) ? (task->mem_used - size) : 0U;
    }
    ros_port_critical_exit();
}

#endif /* ROS_USE_MEM_STATS */

/* size_t -> uint32_t（用于统计字段；超范围截断） */
static uint32_t ros_mem_size32(size_t size)
{
#if SIZE_MAX > UINT32_MAX
    if (size > (size_t)UINT32_MAX) {
        return UINT32_MAX;
    }
#endif
    return (uint32_t)size;
}

/* ============================== 堆内部实现 ============================== */

/*
 * 物理布局：内存池被切分为连续的块，每块头包含：
 *   size      块总大小（含头），低 1 位标记是否空闲
 *   prev_phys 物理前一块指针（首块为 NULL）
 *   u.free    空闲时挂入两级空闲链表
 *   u.used    已分配时保存用户辅助指针
 *
 * 空闲块索引（两级位图）：
 *   FL 为大类（log2 大小），SL 为大类内再分 2^MEM_SL_SHIFT 个小类；
 *   分配时用 mapping_search 向上取整定位，再从位图中找第一个可用块。
 */

/* 对齐：64 位 16 字节，32 位 8 字节；块头大小天然是对齐倍数 */
#define MEM_ALIGN       ((size_t)(sizeof(void *) * 2U))
#define MEM_ALIGN_UP(x) (((x) + (MEM_ALIGN - 1U)) & ~(MEM_ALIGN - 1U))
#define MEM_SIZE_MASK   (~(MEM_ALIGN - 1U))
#define MEM_FLAG_FREE   ((size_t)1U)

typedef struct mem_block {
    size_t size;                    /* 块总大小 | FREE 标志 */
    struct mem_block *prev_phys;    /* 物理前一块（首块为 NULL） */
    union {
        struct {
            struct mem_block *next;
            struct mem_block *prev;
        } free;
        struct {
            void *data;             /* 用户辅助信息 */
        } used;
    } u;
} mem_block_t;

/* 块头必须是对齐倍数，否则用户指针无法保证对齐 */
typedef char mem_block_align_check[
    ((sizeof(mem_block_t) % MEM_ALIGN) == 0U) ? 1 : -1
];

#define MEM_HDR_SIZE    ((size_t)sizeof(mem_block_t))
/* 最小块：块头 + 至少一个对齐单位的载荷，保证切割后仍可管理 */
#define MEM_BLOCK_MIN   (MEM_ALIGN_UP(MEM_HDR_SIZE + MEM_ALIGN))

#ifndef MEM_FL_COUNT
#define MEM_FL_COUNT    29U         /* 最大可管理约 2^29 字节（512MB） */
#endif
#ifndef MEM_SL_SHIFT
#define MEM_SL_SHIFT    3U          /* 每个大类再分 8 个小类 */
#endif
#define MEM_SL_COUNT    (1U << MEM_SL_SHIFT)

typedef char mem_fl_count_check[(MEM_FL_COUNT <= 32U) ? 1 : -1];

/* 堆信息（字节数含块头开销，见各字段说明） */
typedef struct mem_info {
    size_t   total_bytes;       /* 内存池总大小 */
    size_t   used_bytes;        /* 已分配块的可用字节数（不含块头） */
    size_t   free_bytes;        /* 空闲块的可用字节数（不含块头） */
    size_t   max_free_bytes;    /* 最大空闲块的可用字节数 */
    uint32_t blocks;            /* 块总数 */
    uint32_t used_blocks;       /* 已分配块数 */
} mem_info_t;

static mem_block_t *s_free[MEM_FL_COUNT][MEM_SL_COUNT];
static uint32_t     s_fl_bitmap;
static uint32_t     s_sl_bitmap[MEM_FL_COUNT];
static mem_block_t *s_heap;
static uint8_t     *s_heap_end;
static bool         s_ready;

#define MEM_GET_SIZE(b) ((b)->size & MEM_SIZE_MASK)
#define MEM_IS_FREE(b)  (((b)->size & MEM_FLAG_FREE) != 0U)

/* 最高有效位下标（0 基）；0 返回 -1 */
static int mem_fls(size_t x)
{
    if (x == 0U) {
        return -1;
    }
#if defined(__GNUC__) && defined(__SIZEOF_SIZE_T__)
#  if (__SIZEOF_SIZE_T__ == 8)
    return 63 - (int)__builtin_clzll((unsigned long long)x);
#  else
    return 31 - (int)__builtin_clz((unsigned int)x);
#  endif
#else
    {
        int r = 0;

        while ((x >>= 1) != 0U) {
            r++;
        }
        return r;
    }
#endif
}

/* 最低有效位下标（0 基）；0 返回 -1 */
static int mem_ffs(uint32_t x)
{
    if (x == 0U) {
        return -1;
    }
#if defined(__GNUC__)
    return (int)__builtin_ctz(x);
#else
    {
        int r = 0;

        while ((x & 1U) == 0U) {
            x >>= 1;
            r++;
        }
        return r;
    }
#endif
}

/* 大小 -> (FL, SL)：直接映射（用于插入/删除） */
static void mem_mapping(size_t size, int *fl, int *sl)
{
    int f;

    if (size < ((size_t)1U << MEM_SL_SHIFT)) {
        *fl = 0;
        *sl = (int)size;
        return;
    }
    f = mem_fls(size);
    if (f >= (int)MEM_FL_COUNT) {
        *fl = (int)MEM_FL_COUNT - 1;
        *sl = (int)MEM_SL_COUNT - 1;
        return;
    }
    *fl = f;
    *sl = (int)((size >> (f - (int)MEM_SL_SHIFT)) & (MEM_SL_COUNT - 1U));
}

/* 大小 -> (FL, SL)：向上取整（用于查找，确保分类下界 >= 请求） */
static void mem_mapping_search(size_t size, int *fl, int *sl)
{
    int f;

    if (size < ((size_t)1U << MEM_SL_SHIFT)) {
        *fl = 0;
        *sl = (int)size;
        return;
    }
    f = mem_fls(size);
    if (f > (int)MEM_SL_SHIFT) {
        size += (((size_t)1U << (f - (int)MEM_SL_SHIFT)) - 1U);
    }
    mem_mapping(size, fl, sl);
}

static void mem_list_insert(mem_block_t *b)
{
    int fl;
    int sl;

    mem_mapping(MEM_GET_SIZE(b), &fl, &sl);
    b->u.free.prev = NULL;
    b->u.free.next = s_free[fl][sl];
    if (b->u.free.next != NULL) {
        b->u.free.next->u.free.prev = b;
    }
    s_free[fl][sl] = b;
    s_fl_bitmap |= ((uint32_t)1U << (unsigned)fl);
    s_sl_bitmap[fl] |= ((uint32_t)1U << (unsigned)sl);
}

static void mem_list_remove(mem_block_t *b)
{
    int fl;
    int sl;

    mem_mapping(MEM_GET_SIZE(b), &fl, &sl);
    if (b->u.free.prev != NULL) {
        b->u.free.prev->u.free.next = b->u.free.next;
    } else {
        s_free[fl][sl] = b->u.free.next;
    }
    if (b->u.free.next != NULL) {
        b->u.free.next->u.free.prev = b->u.free.prev;
    }
    b->u.free.next = NULL;
    b->u.free.prev = NULL;

    if (s_free[fl][sl] == NULL) {
        s_sl_bitmap[fl] &= ~((uint32_t)1U << (unsigned)sl);
        if (s_sl_bitmap[fl] == 0U) {
            s_fl_bitmap &= ~((uint32_t)1U << (unsigned)fl);
        }
    }
}

static void *mem_user(mem_block_t *b)
{
    return (void *)((uint8_t *)b + MEM_HDR_SIZE);
}

static mem_block_t *mem_block_of(void *ptr)
{
    return (mem_block_t *)((uint8_t *)ptr - MEM_HDR_SIZE);
}

/* 物理后一块；最后一块的下一地址等于堆尾，返回 NULL */
static mem_block_t *mem_phys_next(mem_block_t *b)
{
    uint8_t *p = (uint8_t *)b + MEM_GET_SIZE(b);

    return (p < s_heap_end) ? (mem_block_t *)p : NULL;
}

static bool mem_ptr_valid(mem_block_t *b)
{
    return (b != NULL && (uint8_t *)b >= (uint8_t *)s_heap &&
            (uint8_t *)b < s_heap_end);
}

/*
 * 吸收 b 之后所有相邻空闲块（b 自身标志位保持不变）。
 * 返回合并后的块总大小；调用方负责修正新的物理后继的 prev_phys。
 */
static size_t mem_absorb_next(mem_block_t *b)
{
    size_t size = MEM_GET_SIZE(b);
    mem_block_t *next = mem_phys_next(b);

    while (next != NULL && MEM_IS_FREE(next)) {
        mem_list_remove(next);
        size += MEM_GET_SIZE(next);
        b->size = size | (b->size & MEM_FLAG_FREE);
        next = mem_phys_next(b);
    }
    return size;
}

/* 把已使用的 b 收缩到 want，剩余部分成为空闲块 */
static void mem_trim(mem_block_t *b, size_t want)
{
    size_t cur = MEM_GET_SIZE(b);
    mem_block_t *rest;
    mem_block_t *after;

    if (cur < want + MEM_BLOCK_MIN) {
        return;
    }
    rest = (mem_block_t *)((uint8_t *)b + want);
    rest->size = (cur - want) | MEM_FLAG_FREE;
    rest->prev_phys = b;
    rest->u.free.next = NULL;
    rest->u.free.prev = NULL;
    b->size = want;

    /* 收缩产生的空闲块可能与后面的空闲块相邻，先合并 */
    (void)mem_absorb_next(rest);
    after = mem_phys_next(rest);
    if (after != NULL) {
        after->prev_phys = rest;
    }
    mem_list_insert(rest);
}

/* 在空闲链表中找第一个容量 >= want 的块 */
static mem_block_t *mem_find(size_t want)
{
    int fl;
    int sl;
    uint32_t sl_map;

    mem_mapping_search(want, &fl, &sl);
    if (fl >= (int)MEM_FL_COUNT) {
        return NULL;
    }

    while (fl < (int)MEM_FL_COUNT) {
        sl_map = s_sl_bitmap[fl] & (~(uint32_t)0 << (unsigned)sl);
        while (sl_map != 0U) {
            int idx = mem_ffs(sl_map);
            mem_block_t *b;

            if (idx < 0) {
                break;
            }
            b = s_free[fl][idx];
            while (b != NULL) {
                if (MEM_GET_SIZE(b) >= want) {
                    return b;
                }
                b = b->u.free.next;
            }
            sl_map &= ~((uint32_t)1U << (unsigned)idx);
        }
        fl++;
        sl = 0;
    }
    return NULL;
}

/* 初始化内存池；返回 0 成功，参数非法或池太小返回 -1 */
static int mem_init(void *pool, size_t size)
{
    uintptr_t start;
    uintptr_t end;
    size_t total;

    s_ready = false;
    s_heap = NULL;
    s_heap_end = NULL;
    s_fl_bitmap = 0U;
    memset(s_free, 0, sizeof(s_free));
    memset(s_sl_bitmap, 0, sizeof(s_sl_bitmap));

    if (pool == NULL || size < (MEM_BLOCK_MIN + MEM_ALIGN)) {
        return -1;
    }

    start = (uintptr_t)pool;
    start = (start + (MEM_ALIGN - 1U)) & ~((uintptr_t)MEM_ALIGN - 1U);
    end = ((uintptr_t)pool + size) & ~((uintptr_t)MEM_ALIGN - 1U);
    if (end <= start + MEM_BLOCK_MIN) {
        return -1;
    }
    total = (size_t)(end - start);

    s_heap = (mem_block_t *)start;
    s_heap_end = (uint8_t *)end;
    s_heap->size = total | MEM_FLAG_FREE;
    s_heap->prev_phys = NULL;
    s_heap->u.free.next = NULL;
    s_heap->u.free.prev = NULL;
    s_ready = true;
    mem_list_insert(s_heap);
    return 0;
}

/* 从堆中分配 size 字节；失败返回 NULL */
static void *mem_alloc(size_t size)
{
    size_t want;
    mem_block_t *b;

    if (!s_ready) {
        return NULL;
    }
    if (size > (SIZE_MAX - MEM_HDR_SIZE - MEM_ALIGN)) {
        return NULL;
    }
    want = MEM_ALIGN_UP(size) + MEM_HDR_SIZE;
    if (want < MEM_BLOCK_MIN) {
        want = MEM_BLOCK_MIN;
    }

    b = mem_find(want);
    if (b == NULL) {
        return NULL;
    }
    mem_list_remove(b);
    b->size = MEM_GET_SIZE(b);      /* 清除 FREE 标志 */
    b->u.used.data = NULL;
    mem_trim(b, want);
    return mem_user(b);
}

/* 释放堆块；NULL 为空操作，非法指针被忽略 */
static void mem_free(void *ptr)
{
    mem_block_t *b;
    mem_block_t *next;
    mem_block_t *prev;
    size_t size;

    if (!s_ready || ptr == NULL) {
        return;
    }
    b = mem_block_of(ptr);
    if (!mem_ptr_valid(b) || MEM_IS_FREE(b)) {
        return;
    }

    /* 标记为空闲并吸收后继空闲块 */
    b->size = MEM_GET_SIZE(b) | MEM_FLAG_FREE;
    size = mem_absorb_next(b);
    b->size = size | MEM_FLAG_FREE;

    /* 与前一块合并 */
    prev = b->prev_phys;
    if (prev != NULL && mem_ptr_valid(prev) && MEM_IS_FREE(prev)) {
        mem_list_remove(prev);
        prev->size = (MEM_GET_SIZE(prev) + MEM_GET_SIZE(b)) | MEM_FLAG_FREE;
        b = prev;
        size = mem_absorb_next(b);
        b->size = size | MEM_FLAG_FREE;
    }

    next = mem_phys_next(b);
    if (next != NULL) {
        next->prev_phys = b;
    }
    b->u.free.next = NULL;
    b->u.free.prev = NULL;
    mem_list_insert(b);
}

/* 前置声明：realloc 搬移时需要迁移块辅助信息 */
static int mem_set_data(void *ptr, void *data);

/* 调整堆块大小；辅助信息一并迁移 */
static void *mem_realloc(void *ptr, size_t size)
{
    mem_block_t *b;
    size_t want;
    size_t cur;
    void *data;
    void *out;

    if (ptr == NULL) {
        return mem_alloc(size);
    }
    if (size == 0U) {
        mem_free(ptr);
        return NULL;
    }
    if (!s_ready || size > (SIZE_MAX - MEM_HDR_SIZE - MEM_ALIGN)) {
        return NULL;
    }

    b = mem_block_of(ptr);
    if (!mem_ptr_valid(b) || MEM_IS_FREE(b)) {
        return NULL;
    }
    want = MEM_ALIGN_UP(size) + MEM_HDR_SIZE;
    if (want < MEM_BLOCK_MIN) {
        want = MEM_BLOCK_MIN;
    }
    cur = MEM_GET_SIZE(b);

    if (want <= cur) {
        mem_trim(b, want);
        return ptr;
    }

    /* 先吸收后继空闲块，再判断能否原地扩展 */
    {
        size_t avail = mem_absorb_next(b);
        mem_block_t *after;

        b->size = avail;
        after = mem_phys_next(b);
        if (after != NULL) {
            after->prev_phys = b;
        }
        if (avail >= want) {
            mem_trim(b, want);
            return ptr;
        }
    }

    /* 只能搬移：保留辅助信息 */
    data = b->u.used.data;
    out = mem_alloc(size);
    if (out == NULL) {
        return NULL;
    }
    {
        size_t old_payload = cur - MEM_HDR_SIZE;
        size_t copy = (old_payload < size) ? old_payload : size;

        memcpy(out, ptr, copy);
    }
    mem_free(ptr);
    (void)mem_set_data(out, data);
    return out;
}

/* 返回已分配块的可写字节数（不含块头）；非法指针返回 0 */
static size_t mem_size(void *ptr)
{
    mem_block_t *b;

    if (!s_ready || ptr == NULL) {
        return 0U;
    }
    b = mem_block_of(ptr);
    if (!mem_ptr_valid(b) || MEM_IS_FREE(b)) {
        return 0U;
    }
    return MEM_GET_SIZE(b) - MEM_HDR_SIZE;
}

/* 在已分配块上挂辅助信息；非法指针返回 -1 */
static int mem_set_data(void *ptr, void *data)
{
    mem_block_t *b;

    if (!s_ready || ptr == NULL) {
        return -1;
    }
    b = mem_block_of(ptr);
    if (!mem_ptr_valid(b) || MEM_IS_FREE(b)) {
        return -1;
    }
    b->u.used.data = data;
    return 0;
}

/* 取块辅助信息；非法指针返回 NULL */
static void *mem_get_data(void *ptr)
{
    mem_block_t *b;

    if (!s_ready || ptr == NULL) {
        return NULL;
    }
    b = mem_block_of(ptr);
    if (!mem_ptr_valid(b) || MEM_IS_FREE(b)) {
        return NULL;
    }
    return b->u.used.data;
}

/* 遍历物理块，统计堆使用情况；未初始化返回 -1 */
static int mem_get_info(mem_info_t *out)
{
    mem_block_t *b;
    size_t used = 0U;
    size_t freed = 0U;
    size_t max_free = 0U;
    uint32_t blocks = 0U;
    uint32_t used_blocks = 0U;

    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (!s_ready) {
        return -1;
    }

    b = s_heap;
    while (mem_ptr_valid(b)) {
        size_t size = MEM_GET_SIZE(b);

        if (size == 0U || (uint8_t *)b + size > s_heap_end) {
            break;
        }
        blocks++;
        if (MEM_IS_FREE(b)) {
            size_t payload = size - MEM_HDR_SIZE;

            freed += payload;
            if (payload > max_free) {
                max_free = payload;
            }
        } else {
            used += size - MEM_HDR_SIZE;
            used_blocks++;
        }
        b = (mem_block_t *)((uint8_t *)b + size);
    }

    out->total_bytes = (size_t)(s_heap_end - (uint8_t *)s_heap);
    out->used_bytes = used;
    out->free_bytes = freed;
    out->max_free_bytes = max_free;
    out->blocks = blocks;
    out->used_blocks = used_blocks;
    return 0;
}

/* ============================== 对外接口 ============================== */

int ros_mem_init(void *pool, size_t size)
{
    int rc = mem_init(pool, size);

    if (rc != 0) {
        return rc;
    }
#if ROS_USE_MEM_STATS
    /* 重新绑定时清零历史统计，避免旧堆数据污染新池 */
    s_used_untracked = 0U;
    s_used_total = 0U;
    s_peak_total = 0U;
#endif
    return 0;
}

void *ros_mem_malloc(size_t size)
{
    void *ptr = mem_alloc(size);

    if (ptr == NULL) {
        return NULL;
    }
#if ROS_USE_MEM_STATS
    (void)mem_set_data(ptr, ros_current_task);
    ros_mem_account_add(ros_current_task, ros_mem_size32(mem_size(ptr)));
#endif
    return ptr;
}

void *ros_mem_calloc(size_t count, size_t size)
{
    void *ptr;
    size_t total;

    if (count != 0U && size > ((size_t)-1) / count) {
        return NULL;
    }
    total = count * size;
    ptr = ros_mem_malloc(total);
    if (ptr != NULL) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void *ros_mem_realloc(void *ptr, size_t size)
{
    void *out;

    if (ptr == NULL) {
        return ros_mem_malloc(size);
    }
    if (size == 0U) {
        ros_mem_free(ptr);
        return NULL;
    }

#if ROS_USE_MEM_STATS
    {
        ros_task_t *task = (ros_task_t *)mem_get_data(ptr);
        uint32_t old_size = ros_mem_size32(mem_size(ptr));
        uint32_t new_size;

        out = mem_realloc(ptr, size);
        if (out == NULL) {
            return NULL;
        }
        (void)mem_set_data(out, task);
        new_size = ros_mem_size32(mem_size(out));
        if (new_size > old_size) {
            ros_mem_account_add(task, new_size - old_size);
        } else if (new_size < old_size) {
            ros_mem_account_sub(task, old_size - new_size);
        }
    }
#else
    out = mem_realloc(ptr, size);
#endif
    return out;
}

void ros_mem_free(void *ptr)
{
    if (ptr == NULL) {
        return;
    }
#if ROS_USE_MEM_STATS
    {
        ros_task_t *task = (ros_task_t *)mem_get_data(ptr);
        uint32_t size = ros_mem_size32(mem_size(ptr));

        ros_mem_account_sub(task, size);
    }
#endif
    mem_free(ptr);
}

int ros_mem_get_info(ros_mem_info_t *out)
{
    mem_info_t info;

    if (out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    if (mem_get_info(&info) == 0) {
        out->total_bytes = ros_mem_size32(info.total_bytes);
        out->free_bytes = ros_mem_size32(info.free_bytes);
        out->max_free_bytes = ros_mem_size32(info.max_free_bytes);
    }
#if ROS_USE_MEM_STATS
    out->used_bytes = s_used_total;
    out->peak_bytes = s_peak_total;
    out->untracked_bytes = s_used_untracked;
#else
    out->used_bytes = ros_mem_size32(info.used_bytes);
#endif
    return 0;
}
