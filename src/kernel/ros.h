#ifndef ROS_H
#define ROS_H

/*
 * ros.h - 轻量实时内核统一入口（纯 C99，默认静态分配）
 *
 * 与 FreeRTOS / RT-Thread 相比：
 *   - 更轻：所有对象（TCB/栈/队列缓冲/定时器）默认由调用者提供，内核零动态分配；
 *           也可选用 ros_*_create()/ros_*_destroy() 在运行期动态增删对象；
 *   - 更聚焦：任务、信号量、互斥量、消息队列、事件组、任务通知、软件定时器；
 *   - 固定优先级抢占 + 同优先级时间片轮转，唤醒高优先级任务即请求切换；
 *   - 优先级继承、栈水位线、运行时统计、tickless 空闲均可编译期裁剪。
 *
 * 使用方只需包含本文件，其余声明按实现文件拆分在同名头文件中
 * （`src/` 下所有文件名统一带 `ros_` 前缀；每个内核对象的结构体
 *   定义在自身头文件中，公共状态码见 ros_err.h，裁剪开关与常量见 ros_config.h）。
 * `src/` 之外的代码（components / modules / drivers / platforms 等）
 * 包含本文件即可获得全部内核声明，**禁止直接包含 `ros_*.h`**；
 * 仅 `src/kernel/` 内部实现文件可按需包含具体头文件。
 * 标准库与基础组件由 src/common/common.h 提供，使用到的地方需自行包含。
 *   ros_task.h    任务/TCB      ros_sem.h     信号量     ros_mutex.h   互斥量
 *   ros_io.h      标准输入输出  ros_queue.h   消息队列   ros_event.h   事件组
 *   ros_sbuf.h    流式缓冲      ros_msgq.h    变长消息队列
 *   ros_tick.h    tick/延时     ros_sched.h   调度器     ros_wait.h    等待队列
 *   ros_idle.h    空闲任务      ros_stats.h   运行时统计
 *   ros_isr.h     中断上下文 API                         ros_port.h    移植层接口
 *   libc/mem.h     内存分配
 *   ros_trace.h   事件跟踪宏    ros_err.h     公共状态码
 *   ros_rtc.h     实时时钟/Unix 时间
 *   ros_config.h  编译期裁剪开关（含 ROS_VERSION 版本宏）
 *   版本/构建信息注册表见 src/app/version.h（version_register/version_print）
 *
 * 典型使用顺序：
 *   ros_init();                       // 初始化内核
 *   ros_task_create(...);             // 创建任务
 *   ros_sched_start();                // 启动调度（通常不返回）
 */

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

#include "ros_config.h"  /* 裁剪开关与优先级常量 */
#include "ros_err.h"     /* 状态码 */
#include "libc/mem.h"
#include "ros_io.h"
#include "ros_task.h"
#include "ros_sem.h"
#include "ros_mutex.h"
#include "ros_queue.h"
#include "ros_sbuf.h"
#include "ros_msgq.h"
#include "ros_event.h"
#include "ros_timers.h"
#include "ros_tick.h"
#include "ros_sched.h"
#include "ros_wait.h"
#include "ros_idle.h"
#include "ros_stats.h"
#include "ros_isr.h"
#include "ros_trace.h"
#include "ros_rtc.h"
#include "ros_port.h"

/* ============================== 内核内部工具 ============================== */

/* 内核日志 tag，避免各处重复字符串字面量 */
#define ROS_TAG "ros"

/* 对象是否已初始化（所有内核对象都带 initialized 字段） */
#define ROS_OBJ_VALID(p) ((p) != NULL && (p)->initialized)

/*
 * 取 32 位整数最低置位编号（0..31），v 为 0 时返回 -1。
 * 优先级 0 最高，因此结果直接就是最高优先级编号。
 * 就绪位图与等待队列位图共用：GCC/Clang 走硬件指令，其他编译器用循环。
 */
static inline int ros_ctz32(uint32_t v)
{
#if defined(__GNUC__) || defined(__clang__)
    return (v == 0U) ? -1 : __builtin_ctz(v);
#else
    int n = 0;

    if (v == 0U) {
        return -1;
    }
    while ((v & 1U) == 0U) {
        v >>= 1;
        n++;
    }
    return n;
#endif
}

#ifdef __cplusplus
extern "C" {
#endif

/* ============================== 内核生命周期（ros.c） ============================== */

/* 初始化内核（就绪表/延时表/定时器表/空闲任务），必须在创建任务前调用 */
void ros_init(void);

/* 启动调度器；Windows 模拟端调用 ros_stop() 后会返回 */
void ros_sched_start(void);

/* 停止调度（仅 Windows 模拟端有意义，返回 main；单片机端通常不调用） */
void ros_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* ROS_H */
