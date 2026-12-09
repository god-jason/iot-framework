/*
 * mem.c - TLSF 风格内存分配器实现
 *
 * 物理布局：内存池被切分为连续的块，每块头包含：
 *   size      块总大小（含头），低 1 位标记是否空闲
 *   prev_phys 物理前一块指针（首块为 NULL）
 *   u.free    空闲时挂入两级空闲链表
 *   u.used    已分配时保存用户辅助指针
 *
 * 空闲块索引（两级位图）：
 *   FL 为大类（log2 大小），SL 为大类内再分 2^MEM_SL_SHIFT 个小类；
 *   分配时用 mapping_search 向上取整定位，再从位图中找第一个可用块。
 *
 * 复杂度：定位 O(1)，同分类内链表扫描；释放 O(1) + 合并。
 */

#include "mem.h"

#include <string.h>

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

static mem_block_t *s_free[MEM_FL_COUNT][MEM_SL_COUNT];
static uint32_t     s_fl_bitmap;
static uint32_t     s_sl_bitmap[MEM_FL_COUNT];
static mem_block_t *s_heap;
static uint8_t     *s_heap_end;
static bool         s_ready;

#define MEM_GET_SIZE(b) ((b)->size & MEM_SIZE_MASK)
#define MEM_IS_FREE(b)  (((b)->size & MEM_FLAG_FREE) != 0U)

/* ============================== 位运算与映射 ============================== */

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

/* ============================== 空闲链表 ============================== */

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

/* ============================== 块操作 ============================== */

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

/* ============================== 对外接口 ============================== */

int mem_init(void *pool, size_t size)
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

void *mem_alloc(size_t size)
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

void *mem_calloc(size_t count, size_t size)
{
    void *ptr;
    size_t total;

    if (count != 0U && size > (SIZE_MAX / count)) {
        return NULL;
    }
    total = count * size;
    ptr = mem_alloc(total);
    if (ptr != NULL && total > 0U) {
        memset(ptr, 0, total);
    }
    return ptr;
}

void mem_free(void *ptr)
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

void *mem_realloc(void *ptr, size_t size)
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

size_t mem_size(void *ptr)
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

int mem_set_data(void *ptr, void *data)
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

void *mem_get_data(void *ptr)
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

int mem_walk(mem_walk_fn fn, void *user)
{
    mem_block_t *b;

    if (!s_ready || fn == NULL) {
        return -1;
    }

    b = s_heap;
    while (mem_ptr_valid(b)) {
        size_t size = MEM_GET_SIZE(b);

        if (size == 0U || (uint8_t *)b + size > s_heap_end) {
            break;                              /* 结构异常：停止遍历 */
        }
        if (!MEM_IS_FREE(b)) {
            if (!fn(mem_user(b), size - MEM_HDR_SIZE, b->u.used.data, user)) {
                break;
            }
        }
        b = (mem_block_t *)((uint8_t *)b + size);
    }
    return 0;
}

int mem_get_info(mem_info_t *out)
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
