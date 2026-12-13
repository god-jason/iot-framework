#ifndef HAL_MPU_H
#define HAL_MPU_H

/*
 * MPU（内存保护单元）封装：把一段内存设为「特权态也不可访问」。
 *
 * 当前用途只有一个：任务栈底守护。栈向下增长，把栈底预留的
 * HAL_MPU_GUARD_SIZE 字节设为不可访问后，一旦栈溢出写越界，
 * 会在破坏相邻内存之前立即触发 MemManage（未使能时升级为 HardFault），
 * 从而把「静默踩内存」变成「可定位的崩溃」。
 *
 * 平台差异：
 *   - 带 MPU 的 Cortex-M（M4/M7）：真实生效；
 *   - 无 MPU 的 Cortex-M3（如 STM32F103）：全部为空实现，
 *     返回 HAL_NOT_SUPPORTED / false，调用方回退到栈底魔数校验；
 *   - PC 模拟端不编入本模块（移植层直接返回不支持）。
 *
 * 约束：
 *   - 守护粒度 HAL_MPU_GUARD_SIZE，ARMv7-M 的 MPU 最小 region 为 32 字节；
 *   - 每守护一段占用一个硬件 region，最多同时守护 HAL_MPU_MAX_GUARD 段，
 *     用尽后返回 HAL_NO_MEMORY（调用方回退到软件校验）；
 *   - 内部不关中断也不加锁，只在任务创建/销毁路径调用，调用方需串行化。
 */

#include "hal_def.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 守护区大小（字节）：必须是 2 的幂且不小于 32 */
#define HAL_MPU_GUARD_SIZE      32u

/* 最多同时守护的段数上限（受硬件 region 数限制，实际取两者较小值） */
#define HAL_MPU_MAX_GUARD       8u

/* MPU 是否可用：平台无 MPU 返回 false */
bool hal_mpu_is_supported(void);

/*
 * 使能 MPU。
 * 打开 PRIVDEFENA（特权态默认内存映射仍然有效），因此只需配置受保护区域；
 * 未使能 MemManage 异常时，MPU 违规会升级为 HardFault，沿用现有崩溃处理。
 * 返回 : HAL_OK；无 MPU 返回 HAL_NOT_SUPPORTED。重复调用是幂等的。
 */
int hal_mpu_init(void);

/*
 * 守护栈底：把 [stack_base - HAL_MPU_GUARD_SIZE, stack_base) 设为不可访问。
 * stack_base : 可用栈的最低地址，必须按 HAL_MPU_GUARD_SIZE 对齐。
 * 返回       : HAL_OK；参数非法 HAL_INVALID_PARAM；
 *              平台无 MPU HAL_NOT_SUPPORTED；region 用尽 HAL_NO_MEMORY；
 *              同一地址重复守护也返回 HAL_OK。
 */
int hal_mpu_guard_stack(const void *stack_base);

/*
 * 解除栈底守护（任务销毁时调用）。
 * 返回 : HAL_OK；该地址未被守护返回 HAL_NOT_FOUND（幂等，无副作用）；
 *        平台无 MPU 返回 HAL_NOT_SUPPORTED。
 */
int hal_mpu_unguard_stack(const void *stack_base);

/* 当前已守护的段数（诊断用） */
uint32_t hal_mpu_guard_count(void);

#ifdef __cplusplus
}
#endif

#endif /* HAL_MPU_H */
