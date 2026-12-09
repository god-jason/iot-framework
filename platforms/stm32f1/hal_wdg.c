/*
 * hal_wdg.c - STM32F1 IWDG / WWDG 寄存器实现（不依赖 Cube HAL）
 */

#if defined(ROS_STM32_F1)

#include "hal.h"
#include "stm32f10x.h"

#define STM32_IWDG_KEY_ENABLE   0xCCCCU
#define STM32_IWDG_KEY_RELOAD   0xAAAAU
#define STM32_IWDG_KEY_ACCESS   0x5555U

#define STM32_RCC_CSR_IWDGRSTF  (1UL << 29)
#define STM32_RCC_CSR_WWDGRSTF  (1UL << 30)
#define STM32_RCC_CSR_RMVF      (1UL << 24)

#define STM32_IWDG_LSI_HZ       40000U

/* 由 RCC_CFGR.PPRE1(bit10:8) 计算 APB1 时钟（WWDG 计数时钟源为 PCLK1）。 */
static uint32_t stm32_pclk1(void)
{
    uint32_t pre = (RCC->CFGR >> 8) & 0x7U;

    switch (pre) {
    case 4U: return SystemCoreClock / 2U;
    case 5U: return SystemCoreClock / 4U;
    case 6U: return SystemCoreClock / 8U;
    case 7U: return SystemCoreClock / 16U;
    default: return SystemCoreClock;
    }
}

/* IWDG：返回 PR 编码，reload 由输出参数带回。 */
/* LSI≈40kHz，total = timeout_ms*40；遍历 PR 0..6（分频 4<<pr），
 * 取使 RLR<=0xFFF 的最小分频；都超出时用最大分频与 0xFFF。 */
static uint32_t stm32_iwdg_calc(uint32_t timeout_ms, uint32_t *reload)
{
    uint32_t total = timeout_ms * (STM32_IWDG_LSI_HZ / 1000U);
    uint32_t pr;

    if (total == 0U) {
        total = 1U;
    }
    for (pr = 0U; pr < 7U; pr++) {
        uint32_t divider = 4U << pr;
        uint32_t rlr = total / divider;

        if (rlr <= 0xFFFU) {
            *reload = (rlr == 0U) ? 1U : rlr;
            return pr;
        }
    }
    *reload = 0xFFFU;
    return 6U;
}

/* 计算 WWDG 超时对应的计数器与预分频编码。
 * 计数时钟 = PCLK1/4096/2^WDGTB，计数器只有 7 位（每步约 1 个计数周期）。
 * 选取使超时步数不超过 64 的最小 WDGTB；window_ms 用于计算下窗口值
 * （CFR.W[6:0]，必须小于计数器上限）。
 * 输出 *window，返回 WDGTB(0..3)。 */
static uint32_t stm32_wwdg_calc(uint32_t timeout_ms, uint32_t window_ms,
                                uint32_t *window)
{
    uint32_t pclk = stm32_pclk1();
    uint32_t wdgtb;
    uint32_t counter = 0U;

    for (wdgtb = 0U; wdgtb < 4U; wdgtb++) {
        uint32_t ticks = (pclk / 4096U) >> wdgtb;

        if (ticks != 0U) {
            uint32_t t = (ticks / 1000U) * timeout_ms;

            if (t <= 64U) {
                counter = (t == 0U) ? 1U : t;
                break;
            }
        }
        counter = 64U;
    }

    if (counter == 0U) {
        counter = 64U;
    }
    if (wdgtb > 3U) {
        wdgtb = 3U;
    }
    *window = counter;
    if (window_ms > 0U) {
        uint32_t ticks = (pclk / 4096U) >> wdgtb;

        if (ticks != 0U) {
            uint32_t w = (ticks / 1000U) * window_ms;

            if (w < counter) {
                *window = (w == 0U) ? 1U : w;
            }
        }
    }
    return wdgtb;
}

/* 初始化独立看门狗或窗口看门狗。
 * IWDG：写 KR=0x5555 解锁 PR/RLR，等 SR 更新完成再 KR=0xAAAA 重装。
 * WWDG：CFR 配置窗口与 WDGTB，CR 写入计数值；此时 WDGA 未置位，尚未启动。
 * 超时为 0 或类型非法返回 HAL_INVALID_PARAM；成功返回 HAL_OK。 */
int hal_wdg_init(hal_wdg_t *handle, const hal_wdg_config_t *config)
{
    uint32_t reload;
    uint32_t pr;
    uint32_t window;
    uint32_t wdgtb;

    if ((handle == NULL) || (config == NULL) || (config->timeout_ms == 0U)) {
        return HAL_INVALID_PARAM;
    }

    if (config->type == HAL_WDG_INDEPENDENT) {
        pr = stm32_iwdg_calc(config->timeout_ms, &reload);

        IWDG->KR = STM32_IWDG_KEY_ACCESS;
        IWDG->PR = pr;
        IWDG->RLR = reload;
        while ((IWDG->SR & 0x3U) != 0U) {
            ;
        }
        IWDG->KR = STM32_IWDG_KEY_RELOAD;
    } else if (config->type == HAL_WDG_WINDOW) {
        wdgtb = stm32_wwdg_calc(config->timeout_ms, config->window_ms,
                               &window);
        WWDG->CFR = (window & 0x7FU) | ((wdgtb & 0x3U) << 7);
        WWDG->CR = (window & 0x7FU);
    } else {
        return HAL_INVALID_PARAM;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 启动看门狗。
 * IWDG 写 KR=0xCCCC 启动；WWDG 置 CR.WDGA。
 * 未初始化返回 HAL_NOT_READY；启动后 F1 上不可再停止。 */
int hal_wdg_start(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    if (handle->config.type == HAL_WDG_INDEPENDENT) {
        IWDG->KR = STM32_IWDG_KEY_ENABLE;
    } else {
        WWDG->CR |= (1UL << 7);
    }
    return HAL_OK;
}

/* 刷新（喂狗）。
 * IWDG 写 KR=0xAAAA；WWDG 需在窗口内：过早喂狗返回 HAL_PERMISSION，
 * 合法时把计数重装到 0x7F 并保留 WDGA。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_NOT_READY/HAL_PERMISSION。 */
int hal_wdg_refresh(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }

    if (handle->config.type == HAL_WDG_INDEPENDENT) {
        IWDG->KR = STM32_IWDG_KEY_RELOAD;
    } else {
        /* 窗口内喂狗：写回窗口值（低位 7 位），保留 WDGA */
        uint32_t counter = WWDG->CR & 0x7FU;
        uint32_t window = WWDG->CFR & 0x7FU;

        if (counter > window) {
            return HAL_PERMISSION;
        }
        /* 刷新到最大计数值 0x7F，保留 WDGA。 */
        WWDG->CR = (WWDG->CR & 0x80U) | 0x7FU;
    }
    return HAL_OK;
}

/* 停止看门狗：F1 的 IWDG 一旦启动无法停止，WWDG 也只能靠复位清除，
 * 故恒返回 HAL_NOT_SUPPORTED。 */
int hal_wdg_stop(hal_wdg_t *handle)
{
    HAL_UNUSED(handle);
    /* F1 的 IWDG 一旦启动无法停止；WWDG 同样只能复位清除。 */
    return HAL_NOT_SUPPORTED;
}

/* 查询本次复位是否由 IWDG/WWDG 触发（读 RCC_CSR 对应标志）。 */
bool hal_wdg_is_reset(void)
{
    return ((RCC->CSR & (STM32_RCC_CSR_IWDGRSTF |
                         STM32_RCC_CSR_WWDGRSTF)) != 0U);
}

/* 清除 RCC 复位标志（写 CSR.RMVF）。 */
void hal_wdg_clear_reset_flag(void)
{
    RCC->CSR |= STM32_RCC_CSR_RMVF;
}

#endif /* ROS_STM32_F1 */
