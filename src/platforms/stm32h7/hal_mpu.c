/*
 * hal_mpu.c - Cortex-M7 MPU 封装（STM32H7）
 *
 * 直接操作 ARMv7-M MPU 寄存器，不依赖 Cube HAL：
 *   MPU_TYPE(0xE000ED90) 硬件 region 数
 *   MPU_CTRL(0xE000ED94) 使能位 / 特权态默认映射
 *   MPU_RNR (0xE000ED98) region 号
 *   MPU_RBAR(0xE000ED9C) 基址
 *   MPU_RASR(0xE000EDA0) 大小/权限/使能
 *
 * 只做一件事：把一个 32B 对齐的栈底段设为「不可访问」。
 * 打开 PRIVDEFENA 后其它地址仍走默认内存映射，因此不必描述整张内存表。
 */

#include "hal.h"

#define HAL_MPU_TYPE    (*(volatile uint32_t *)0xE000ED90UL)
#define HAL_MPU_CTRL    (*(volatile uint32_t *)0xE000ED94UL)
#define HAL_MPU_RNR     (*(volatile uint32_t *)0xE000ED98UL)
#define HAL_MPU_RBAR    (*(volatile uint32_t *)0xE000ED9CUL)
#define HAL_MPU_RASR    (*(volatile uint32_t *)0xE000EDA0UL)

#define HAL_MPU_CTRL_ENABLE         (1UL << 0)
#define HAL_MPU_CTRL_PRIVDEFENA     (1UL << 2)

#define HAL_MPU_RASR_ENABLE         (1UL << 0)
#define HAL_MPU_RASR_SIZE_32B       (4UL << 1)   /* SIZE = log2(32) - 1 */
#define HAL_MPU_RASR_AP_NO_ACCESS   (0UL << 24)  /* 特权/非特权均不可访问 */
#define HAL_MPU_RASR_XN             (1UL << 28)  /* 不可执行 */

/* 已守护的栈底地址；下标即 MPU region 号，NULL 表示该 region 空闲 */
static const void *s_guard_base[HAL_MPU_MAX_GUARD];
static uint8_t s_region_num;
static uint8_t s_mpu_ready;

/* MPU 寄存器写入后需要屏障，保证后续访存看到新配置 */
static void hal_mpu_barrier(void)
{
    __asm volatile ("dsb" ::: "memory");
    __asm volatile ("isb" ::: "memory");
}

bool hal_mpu_is_supported(void)
{
    return (((HAL_MPU_TYPE >> 8) & 0xFFUL) != 0UL);
}

int hal_mpu_init(void)
{
    uint32_t regions;
    uint32_t i;

    if (s_mpu_ready != 0U) {
        return HAL_OK;
    }
    if (!hal_mpu_is_supported()) {
        return HAL_NOT_SUPPORTED;
    }

    regions = (HAL_MPU_TYPE >> 8) & 0xFFUL;
    if (regions > HAL_MPU_MAX_GUARD) {
        regions = HAL_MPU_MAX_GUARD;
    }

    /* 关 MPU → 清全部 region → 打开「使能 + 特权态默认映射」 */
    HAL_MPU_CTRL = 0UL;
    hal_mpu_barrier();
    for (i = 0UL; i < regions; i++) {
        HAL_MPU_RNR = i;
        HAL_MPU_RBAR = 0UL;
        HAL_MPU_RASR = 0UL;
    }
    hal_mpu_barrier();
    HAL_MPU_CTRL = HAL_MPU_CTRL_PRIVDEFENA | HAL_MPU_CTRL_ENABLE;
    hal_mpu_barrier();

    for (i = 0UL; i < HAL_MPU_MAX_GUARD; i++) {
        s_guard_base[i] = NULL;
    }
    s_region_num = (uint8_t)regions;
    s_mpu_ready = 1U;
    return HAL_OK;
}

int hal_mpu_guard_stack(const void *stack_base)
{
    uint32_t base = (uint32_t)(uintptr_t)stack_base;
    uint32_t i;

    if (s_mpu_ready == 0U && hal_mpu_init() != HAL_OK) {
        return HAL_NOT_SUPPORTED;
    }
    if (stack_base == NULL || base < HAL_MPU_GUARD_SIZE ||
        (base % HAL_MPU_GUARD_SIZE) != 0UL) {
        return HAL_INVALID_PARAM;
    }

    /* 同一地址重复守护：直接成功，保证创建/销毁路径可重入 */
    for (i = 0UL; i < (uint32_t)s_region_num; i++) {
        if (s_guard_base[i] == stack_base) {
            return HAL_OK;
        }
    }

    for (i = 0UL; i < (uint32_t)s_region_num; i++) {
        if (s_guard_base[i] == NULL) {
            break;
        }
    }
    if (i >= (uint32_t)s_region_num) {
        return HAL_NO_MEMORY;       /* region 用尽 */
    }

    HAL_MPU_RNR = i;
    HAL_MPU_RBAR = base - HAL_MPU_GUARD_SIZE;
    HAL_MPU_RASR = HAL_MPU_RASR_ENABLE | HAL_MPU_RASR_SIZE_32B |
                   HAL_MPU_RASR_AP_NO_ACCESS | HAL_MPU_RASR_XN;
    hal_mpu_barrier();

    s_guard_base[i] = stack_base;
    return HAL_OK;
}

int hal_mpu_unguard_stack(const void *stack_base)
{
    uint32_t i;

    if (s_mpu_ready == 0U) {
        return HAL_NOT_SUPPORTED;
    }
    if (stack_base == NULL) {
        return HAL_INVALID_PARAM;
    }

    for (i = 0UL; i < (uint32_t)s_region_num; i++) {
        if (s_guard_base[i] != stack_base) {
            continue;
        }
        HAL_MPU_RNR = i;
        HAL_MPU_RBAR = 0UL;
        HAL_MPU_RASR = 0UL;
        hal_mpu_barrier();
        s_guard_base[i] = NULL;
        return HAL_OK;
    }
    return HAL_NOT_FOUND;
}

uint32_t hal_mpu_guard_count(void)
{
    uint32_t count = 0UL;
    uint32_t i;

    if (s_mpu_ready == 0U) {
        return 0UL;
    }
    for (i = 0UL; i < (uint32_t)s_region_num; i++) {
        if (s_guard_base[i] != NULL) {
            count++;
        }
    }
    return count;
}
