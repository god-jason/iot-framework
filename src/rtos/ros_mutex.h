#ifndef ROS_MUTEX_H
#define ROS_MUTEX_H

/*
 * ros_mutex.h - 互斥量（ros_mutex.c）
 *
 * 非递归、带所有权校验；ROS_USE_PRIORITY_INHERIT 打开时实现优先级继承
 * （含沿阻塞链的递归传播）。同任务重复 lock 返回 ROS_BUSY；解锁时按
 * 「基准优先级 + 仍在持有的各互斥量等待队列最高优先级」重算有效优先级。
 */

#include <stdbool.h>

#include "ros_err.h"    /* 状态码 */
#include "ros_wait.h"   /* ros_wait_queue_t */
#include "ros_task.h"   /* ros_task_t；并前置声明 ros_mutex_t */

#ifdef __cplusplus
extern "C" {
#endif

/* ros_mutex_t 的 typedef 前置声明见 ros_task.h */
struct ros_mutex {
    ros_task_t *owner;             /* 当前持有者，NULL 表示空闲 */
    ros_wait_queue_t wait;         /* 等待该互斥量的任务 */
    bool initialized;               /* 初始化标志 */
#if ROS_USE_RECURSIVE_MUTEX
    bool recursive;                /* 是否允许同任务递归加锁 */
    uint8_t depth;                 /* 递归持有深度 */
#endif
#if ROS_USE_PRIORITY_INHERIT
    list_node_t held_node;         /* 持有者的 held_mutexes 链节点 */
#endif
};

int ros_mutex_init(ros_mutex_t *mutex);
#if ROS_USE_RECURSIVE_MUTEX
/* 初始化为递归互斥量：同任务可重复 lock，需相同次数 unlock */
int ros_mutex_init_recursive(ros_mutex_t *mutex);
#endif
int ros_mutex_lock(ros_mutex_t *mutex, uint32_t timeout);
int ros_mutex_unlock(ros_mutex_t *mutex);

/* 动态创建/销毁：对象由 ros_mem_* 分配，失败返回 NULL */
ros_mutex_t *ros_mutex_create(void);
#if ROS_USE_RECURSIVE_MUTEX
ros_mutex_t *ros_mutex_create_recursive(void);
#endif

/* 销毁动态互斥量；被持有或仍有等待者时返回 ROS_BUSY */
int ros_mutex_destroy(ros_mutex_t *mutex);

#ifdef __cplusplus
}
#endif

#endif /* ROS_MUTEX_H */
