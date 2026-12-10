/*
 * vec.c - 变长数组实现（ros_mem 动态扩容）
 */

#include "vec.h"
#include "common.h"
#include "ros.h"

#include <string.h>

/* 元素地址 */
/*
 * 计算第 index 个元素的地址。
 * 仅供内部使用：不做边界检查，调用方必须先保证 index < len 且 v 有效。
 */
static uint8_t *vec_addr(const vec_t *v, uint32_t index)
{
    return v->data + (size_t)index * v->elem_size;
}

/*
 * 判断 vec 是否可用于元素访问：非 NULL 且 elem_size 非 0。
 * elem_size 为 0 通常意味着未初始化或已 deinit，继续运算会得到错误的地址步长。
 */
static bool vec_valid(const vec_t *v)
{
    return v != NULL && v->elem_size != 0U;
}

/*
 * 预分配至少 cap 个元素的容量（不改变 len）。
 * 扩容策略：已分配过则从当前 cap 翻倍，首次从 4 开始，直到覆盖 cap；
 * 有溢出保护：newcap*2 与 newcap*elem_size 都检查 32 位溢出。
 * 返回 0 成功（cap 已足够时直接返回 0）；参数非法、溢出或 realloc 失败返回 -1，
 * 失败时保持原 data/cap 不变，原内容不丢失。
 * 内存由 ros_mem_realloc 管理，所有权归 vec。
 */
int vec_reserve(vec_t *v, uint32_t cap)
{
    uint32_t newcap;
    uint8_t *data;

    if (!vec_valid(v)) {
        return -1;
    }
    if (cap <= v->cap) {
        return 0;
    }

    newcap = (v->cap != 0U) ? v->cap : 4U;
    while (newcap < cap) {
        if (newcap > UINT32_MAX / 2U) {
            newcap = cap;
            break;
        }
        newcap *= 2U;
    }
    /* 防止 newcap * elem_size 在 32 位下溢出 */
    if (newcap > UINT32_MAX / v->elem_size) {
        return -1;
    }

    data = (uint8_t *)realloc(v->data,
                                      (size_t)newcap * v->elem_size);
    if (data == NULL) {
        return -1;
    }
    v->data = data;
    v->cap = newcap;
    return 0;
}

/*
 * 初始化 vec：清零长度与容量，再按 cap 预分配。
 * 返回 0 成功；v 为 NULL、elem_size 为 0 或内存不足返回 -1。
 * 注意：本函数不释放 v 原有存储，对已初始化的 vec 重复调用会泄漏，
 * 重新初始化前必须先 vec_deinit。
 */
int vec_init(vec_t *v, uint32_t elem_size, uint32_t cap)
{
    if (v == NULL || elem_size == 0U) {
        return -1;
    }
    v->data = NULL;
    v->elem_size = elem_size;
    v->len = 0U;
    v->cap = 0U;
    return vec_reserve(v, cap);
}

/*
 * 释放存储区并把字段清零；v 为 NULL 时直接返回，可重复调用。
 * 不调用元素的析构/释放逻辑（元素必须是 POD 或由调用方自行管理）。
 */
void vec_deinit(vec_t *v)
{
    if (v == NULL) {
        return;
    }
    free(v->data);
    v->data = NULL;
    v->len = 0U;
    v->cap = 0U;
    v->elem_size = 0U;
}

/*
 * 尾部追加一个元素：按 elem_size 字节拷贝到 len 处，必要时自动扩容。
 * 返回 0 成功；v/elem 非法或扩容失败返回 -1（失败时 len 不变）。
 * 易错点：elem 不能指向 v->data 内部——扩容 realloc 可能移动存储区，
 * 导致拷贝源失效；需要自追加时先取副本或改用 vec_insert 的临时副本方案。
 * 非线程安全，调用方需自行加锁。
 */
int vec_push(vec_t *v, const void *elem)
{
    if (!vec_valid(v) || elem == NULL) {
        return -1;
    }
    if (v->len >= v->cap && vec_reserve(v, v->len + 1U) != 0) {
        return -1;
    }
    memcpy(vec_addr(v, v->len), elem, v->elem_size);
    v->len++;
    return 0;
}

/*
 * 弹出尾部元素：len 减一，out 非 NULL 时把元素字节拷贝出去。
 * 返回 0 成功；v 非法或空表返回 -1。
 * 只调整 len，不清除原位置的字节；被弹出对象若持有堆资源需调用方自行释放。
 */
int vec_pop(vec_t *v, void *out)
{
    if (!vec_valid(v) || v->len == 0U) {
        return -1;
    }
    v->len--;
    if (out != NULL) {
        memcpy(out, vec_addr(v, v->len), v->elem_size);
    }
    return 0;
}

/*
 * 在 index 处插入元素（index == len 等价于尾部追加），原 index 起的元素右移。
 * 返回 0 成功；v/elem 非法、index > len 或扩容失败返回 -1。
 * 易错点：elem 不能指向 v->data 内部，扩容后存储区可能搬移，拷贝源会失效。
 * 移动使用 memmove，允许源/目的区间重叠；非线程安全。
 */
int vec_insert(vec_t *v, uint32_t index, const void *elem)
{
    if (!vec_valid(v) || elem == NULL || index > v->len) {
        return -1;
    }
    if (v->len >= v->cap && vec_reserve(v, v->len + 1U) != 0) {
        return -1;
    }
    if (index < v->len) {
        memmove(vec_addr(v, index + 1U), vec_addr(v, index),
                (size_t)(v->len - index) * v->elem_size);
    }
    memcpy(vec_addr(v, index), elem, v->elem_size);
    v->len++;
    return 0;
}

/*
 * 删除 index 处元素：out 非 NULL 时先拷贝被删元素，再把后续元素左移一位。
 * 返回 0 成功；v 非法或 index >= len 返回 -1。
 * 不缩容，也不释放元素可能持有的资源（调用方负责）。
 */
int vec_remove(vec_t *v, uint32_t index, void *out)
{
    if (!vec_valid(v) || index >= v->len) {
        return -1;
    }
    if (out != NULL) {
        memcpy(out, vec_addr(v, index), v->elem_size);
    }
    if (index + 1U < v->len) {
        memmove(vec_addr(v, index), vec_addr(v, index + 1U),
                (size_t)(v->len - index - 1U) * v->elem_size);
    }
    v->len--;
    return 0;
}

/*
 * 调整元素个数到 len：增长时把新增区域清零，缩小则直接截断。
 * 返回 0 成功；v 非法或扩容失败返回 -1（失败时 len 不变）。
 * 缩小不清理尾部残留字节，也不调用元素析构；不改变 capacity。
 */
int vec_resize(vec_t *v, uint32_t len)
{
    uint32_t old;

    if (!vec_valid(v)) {
        return -1;
    }
    if (len > v->cap && vec_reserve(v, len) != 0) {
        return -1;
    }
    old = v->len;
    if (len > old) {
        memset(vec_addr(v, old), 0,
               (size_t)(len - old) * v->elem_size);
    }
    v->len = len;
    return 0;
}

/*
 * 从下标 start 起按 memcmp 逐字节查找首个与 elem 相等的元素。
 * 返回元素下标；未找到、v/elem 为 NULL、elem_size 为 0 或 start >= len 返回 -1。
 * 逐字节比较意味着结构体填充字节不同也会判定不相等；需要语义比较时用 vec_find_if。
 * 不修改容器；遍历期间不要并发增删元素。
 */
int32_t vec_find_from(const vec_t *v, uint32_t start, const void *elem)
{
    uint32_t i;

    if (!vec_valid(v) || elem == NULL || start >= v->len) {
        return -1;
    }
    for (i = start; i < v->len; i++) {
        if (memcmp(vec_addr(v, i), elem, v->elem_size) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* vec_find_from 的从头版本：等价于 start=0，参数/返回语义相同。 */
int32_t vec_find(const vec_t *v, const void *elem)
{
    return vec_find_from(v, 0U, elem);
}

/*
 * 条件查找：pred(elem_ptr, ctx) 返回 true 即命中。
 * pred 收到的是指向容器内部的只读元素指针，回调内不得增删元素或保存该指针。
 * 返回首个命中的下标；未找到、v/pred 非法返回 -1。
 */
int32_t vec_find_if(const vec_t *v,
                    bool (*pred)(const void *elem, void *ctx), void *ctx)
{
    uint32_t i;

    if (!vec_valid(v) || pred == NULL) {
        return -1;
    }
    for (i = 0U; i < v->len; i++) {
        if (pred(vec_addr(v, i), ctx)) {
            return (int32_t)i;
        }
    }
    return -1;
}

/* 逐字节交换，避免按 elem_size 申请临时缓冲区 */
/*
 * 逐字节交换两个元素（n 为元素字节数）。
 * 不按 elem_size 申请临时缓冲区，避免大元素在栈上爆栈；代价是多次单字节操作。
 * 要求 a/b 指向至少 n 字节的可写区域。
 */
static void vec_swap_bytes(uint8_t *a, uint8_t *b, uint32_t n)
{
    uint32_t i;
    uint8_t t;

    for (i = 0U; i < n; i++) {
        t = a[i];
        a[i] = b[i];
        b[i] = t;
    }
}

/* 下沉调整：root 为堆根下标，end 为堆元素个数（不含） */
/*
 * 堆下沉：维护大顶堆性质，root 为起调整的根下标，end 为堆元素个数（不含）。
 * cmp 语义同 qsort（a<b 返回负、相等 0、a>b 返回正）；取较大子节点与根比较，
 * 根已不小于子节点即停止。
 * 仅调整下标，不改变 len；调用方保证 root < end。
 */
static void vec_sift_down(vec_t *v, uint32_t root, uint32_t end,
                          int (*cmp)(const void *a, const void *b))
{
    uint32_t child;

    while ((child = root * 2U + 1U) < end) {
        /* 取较大子节点 */
        if (child + 1U < end &&
            cmp(vec_addr(v, child), vec_addr(v, child + 1U)) < 0) {
            child++;
        }
        if (cmp(vec_addr(v, root), vec_addr(v, child)) >= 0) {
            break;
        }
        vec_swap_bytes(vec_addr(v, root), vec_addr(v, child), v->elem_size);
        root = child;
    }
}

/*
 * 原地堆排序（非稳定），O(n log n)，不申请额外缓冲。
 * cmp 语义同 qsort；v 非法、cmp 为 NULL 或元素少于 2 个时不做任何事。
 * 排序过程只交换元素字节，不改变元素所有权；相等元素的相对顺序可能改变。
 */
void vec_sort(vec_t *v, int (*cmp)(const void *a, const void *b))
{
    uint32_t i;

    if (!vec_valid(v) || cmp == NULL || v->len < 2U) {
        return;
    }
    /* 建大顶堆 */
    for (i = v->len / 2U; i > 0U; i--) {
        vec_sift_down(v, i - 1U, v->len, cmp);
    }
    /* 依次把堆顶换到末尾并缩小堆范围 */
    for (i = v->len - 1U; i > 0U; i--) {
        vec_swap_bytes(vec_addr(v, 0U), vec_addr(v, i), v->elem_size);
        vec_sift_down(v, 0U, i, cmp);
    }
}

/* 原地反转元素顺序，O(n)，无额外内存；v 非法或元素少于 2 个时不做任何事。 */
void vec_reverse(vec_t *v)
{
    uint32_t i;
    uint32_t j;

    if (!vec_valid(v) || v->len < 2U) {
        return;
    }
    for (i = 0U, j = v->len - 1U; i < j; i++, j--) {
        vec_swap_bytes(vec_addr(v, i), vec_addr(v, j), v->elem_size);
    }
}
