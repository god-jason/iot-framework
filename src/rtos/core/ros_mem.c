/*
 * ros_mem.c - 内核统一内存接口
 *
 * 后端固定为 src/rtos/mem（TLSF 风格两级分配器）：
 *   - 应用启动时调用 mem_init() 绑定一块内存池；
 *   - 未初始化前分配返回 NULL；
 *   - 不再使用平台 port_mem_*，也不再额外加分配头。
 *
 * 任务统计（ROS_USE_MEM_STATS）：
 *   - 分配时把当前任务指针（ros_current_task）存到块辅助字段；
 *   - 释放/realloc 时直接通过该指针更新任务 mem_used / mem_peak；
 *   - 非任务上下文（NULL）计入 untracked，不查任务注册表。
 */
#include "ros_config.h"
#include "ros.h"
#include "common.h"
#include "ros_mem.h"
#include "mem.h"

#include <string.h>

/* ------------------------------ 任务统计 ------------------------------ */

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

/* ------------------------------ 分配接口 ------------------------------ */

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
