/*
 * mem.h - 轻量内存分配器（TLSF 风格，两级空闲链表）
 *
 * 特点：
 *   - 基于外部传入的内存池（arena），不内置静态堆，RAM 占用由调用方决定；
 *   - 首次适配 + 两级位图索引（FL/SL），分配/释放接近 O(1)；
 *   - 块头记录物理前块指针，释放时与前后空闲块合并，减少碎片；
 *   - 每个已分配块可挂一个辅助指针（mem_set_data/get_data），
 *     例如记录所属 ros_task_t*，配合 mem_walk 做内存归属分析；
 *   - 不提供锁：沿用内核约定，由调用方保证串行访问。
 *
 * 典型用法：
 *      static uint64_t pool[16 * 1024 / 8];       // 16KB，8 字节对齐
 *      mem_init(pool, sizeof(pool));
 *      void *p = mem_alloc(64);
 *      mem_set_data(p, task);
 *      p = mem_realloc(p, 128);
 *      mem_free(p);
 *
 * 说明：mem_alloc(0) 返回一个最小块；返回的指针按 2*sizeof(void*) 对齐。
 */

#ifndef MEM_H
#define MEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 堆信息（字节数含块头开销，见各字段说明） */
typedef struct mem_info {
    size_t   total_bytes;       /* 内存池总大小 */
    size_t   used_bytes;        /* 已分配块的可用字节数（不含块头） */
    size_t   free_bytes;        /* 空闲块的可用字节数（不含块头） */
    size_t   max_free_bytes;    /* 最大空闲块的可用字节数 */
    uint32_t blocks;            /* 块总数 */
    uint32_t used_blocks;       /* 已分配块数 */
} mem_info_t;

/*
 * 初始化内存池：pool 起始地址会向上对齐，size 为可用字节数。
 * 返回 0 成功；参数非法或池太小返回 -1。
 * 重复调用会丢弃旧堆状态（调用方需保证旧指针不再使用）。
 */
int mem_init(void *pool, size_t size);

/* 分配 size 字节；失败返回 NULL。size 为 0 时返回最小块。 */
void *mem_alloc(size_t size);

/* 分配 count*size 字节并清零；溢出或失败返回 NULL。 */
void *mem_calloc(size_t count, size_t size);

/*
 * 调整块大小：
 *   ptr == NULL 等价 mem_alloc(size)；
 *   size == 0 等价 mem_free(ptr) 并返回 NULL；
 * 原地收缩/增长失败时分配新块并复制数据，附加信息一并迁移。
 */
void *mem_realloc(void *ptr, size_t size);

/* 释放块；NULL 为空操作。 */
void mem_free(void *ptr);

/* 返回已分配块的可写字节数（不含块头）；ptr 非法或已释放返回 0。 */
size_t mem_size(void *ptr);

/*
 * 在块上挂辅助信息（仅对已分配块有效）。
 * 返回 0 成功；ptr 非法或块已释放返回 -1。
 */
int mem_set_data(void *ptr, void *data);

/* 取辅助信息；非法指针或已释放块返回 NULL。 */
void *mem_get_data(void *ptr);

/*
 * 遍历已分配块：
 *   fn(ptr, size, data, user) 返回 false 可提前结束；
 *   size 为块的可用字节数（不含块头），data 为 mem_set_data 设置的值。
 * 返回 0 完成；未初始化或 fn 为 NULL 返回 -1。
 */
typedef bool (*mem_walk_fn)(void *ptr, size_t size, void *data, void *user);
int mem_walk(mem_walk_fn fn, void *user);

/* 查询堆使用情况；返回 0 成功，-1 表示未初始化或参数非法。 */
int mem_get_info(mem_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MEM_H */
