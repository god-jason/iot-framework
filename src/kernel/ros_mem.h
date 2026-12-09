#ifndef ROS_MEM_H
#define ROS_MEM_H

/*
 * 内核内存分配接口（实现见 src/kernel/ros_mem.c）。
 *
 * 堆实现（TLSF 风格两级空闲链表）已并入 ros_mem.c：
 *   - 应用启动时必须先调用 ros_mem_init(pool, size) 绑定外部内存池；
 *   - 未初始化前所有分配返回 NULL；
 *   - 首次适配 + 位图索引，分配/释放接近 O(1)，释放时合并相邻空闲块；
 *   - 返回的指针按 2*sizeof(void*) 对齐；ros_mem_malloc(0) 返回最小块。
 *
 * 任务归属统计（ROS_USE_MEM_STATS，默认开）：
 *   分配的块记录当前任务指针（ros_current_task）；
 *   释放/realloc 时更新该任务的 mem_used / mem_peak，可被 ps / state 读取；
 *   非任务上下文（无当前任务）计入 untracked；
 *   任务销毁前应先释放它分配的内存。
 *
 * 约定：
 *   - 分配失败返回 NULL，调用者必须判空；
 *   - ros_mem_free(NULL) 为空操作；
 *   - 本接口不加锁，多任务环境由调用者保证串行访问。
 */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 绑定内存池并初始化堆。
 * pool 起始地址会向上按指针对齐，size 为可用字节数；
 * 重复调用会丢弃旧堆状态（调用方需保证旧指针不再使用）。
 * 返回 0 成功；参数非法或池太小返回 -1。
 */
int ros_mem_init(void *pool, size_t size);

/* 分配 size 字节；size 为 0 时返回最小块；失败返回 NULL */
void *ros_mem_malloc(size_t size);

/* 分配 count * size 字节并清零；溢出或失败返回 NULL */
void *ros_mem_calloc(size_t count, size_t size);

/* 调整已分配块；ptr 为 NULL 等价 ros_mem_malloc，size 为 0 等价 ros_mem_free */
void *ros_mem_realloc(void *ptr, size_t size);

/* 释放由 ros_mem_malloc/calloc/realloc 返回的内存 */
void ros_mem_free(void *ptr);

/* 堆使用情况，供状态显示/统计 */
typedef struct ros_mem_info {
    uint32_t total_bytes;       /* 堆总容量；0 = 未初始化/不可用 */
    uint32_t used_bytes;        /* 已分配的用户字节数（不含分配器开销） */
    uint32_t peak_bytes;        /* 历史峰值已用字节数 */
    uint32_t free_bytes;        /* 剩余可用字节数 */
    uint32_t max_free_bytes;    /* 最大连续空闲块 */
    uint32_t untracked_bytes;   /* 非任务上下文分配的用户字节 */
} ros_mem_info_t;

/*
 * 查询堆使用情况。
 * 返回 0 成功（未初始化时各字段为 0）；out 为 NULL 返回 -1。
 */
int ros_mem_get_info(ros_mem_info_t *out);

#ifdef __cplusplus
}
#endif

#endif /* ROS_MEM_H */
