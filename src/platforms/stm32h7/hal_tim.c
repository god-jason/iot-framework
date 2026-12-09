/*
 * hal_tim.c - STM32H7 TIM / PWM / CAPTURE / ENCODER HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 *
 * PWM 编号：config.id = 0..N 依次对应 TIM1..TIM17；
 * hal_pwm_init() 内部按编号取静态 Cube 句柄，调用者无需提供实例。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 枚举 TIM1~TIM17 共 17 个定时器编号；芯片未集成的实例在对照表中保持 NULL。 */
#define STM32_PWM_TIM_COUNT    17U

/* 每路定时器的 Cube 句柄。所有 PWM/CAPTURE/ENCODER 共用该表：同一编号的
 * 定时器不能同时用于两种用途，否则后一次 init 会覆盖前一次配置。 */
static TIM_HandleTypeDef s_hpwm_tim[STM32_PWM_TIM_COUNT];

/* 编号到定时器外设基址的映射；缺失实例为 NULL，取实例时判非法。 */
static TIM_TypeDef *const s_pwm_tim_inst[STM32_PWM_TIM_COUNT] = {
    [0] = TIM1,
#ifdef TIM2
    [1] = TIM2,
#endif
#ifdef TIM3
    [2] = TIM3,
#endif
#ifdef TIM4
    [3] = TIM4,
#endif
#ifdef TIM5
    [4] = TIM5,
#endif
#ifdef TIM6
    [5] = TIM6,
#endif
#ifdef TIM7
    [6] = TIM7,
#endif
#ifdef TIM8
    [7] = TIM8,
#endif
#ifdef TIM9
    [8] = TIM9,
#endif
#ifdef TIM10
    [9] = TIM10,
#endif
#ifdef TIM11
    [10] = TIM11,
#endif
#ifdef TIM12
    [11] = TIM12,
#endif
#ifdef TIM13
    [12] = TIM13,
#endif
#ifdef TIM14
    [13] = TIM14,
#endif
#ifdef TIM15
    [14] = TIM15,
#endif
#ifdef TIM16
    [15] = TIM16,
#endif
#ifdef TIM17
    [16] = TIM17,
#endif
};

/* 取静态定时器句柄（清零后填 Instance），供 PWM/捕获/编码器三条路径复用。 */
static TIM_HandleTypeDef *stm32_pwm_instance(uint8_t instance)
{
    TIM_HandleTypeDef *htim;

    if ((instance >= STM32_PWM_TIM_COUNT) ||
        (s_pwm_tim_inst[instance] == NULL)) {
        return NULL;
    }
    htim = &s_hpwm_tim[instance];
    memset(htim, 0, sizeof(*htim));
    htim->Instance = s_pwm_tim_inst[instance];
    return htim;
}

/* 计数方向映射：UP/DOWN 为普通边沿计数，CENTER 选用 CENTERALIGNED1
 * （只在计数器下溢时产生更新事件，ARR 实际周期比边沿模式长一倍）。
 * 中心对齐常用于电机 PWM 以对称输出、降低谐波。 */
static uint32_t stm32_tim_counter_mode(hal_tim_counter_e mode)
{
    switch (mode) {
    case HAL_TIM_COUNTER_DOWN:
        return TIM_COUNTERMODE_DOWN;
    case HAL_TIM_COUNTER_CENTER:
        return TIM_COUNTERMODE_CENTERALIGNED1;
    case HAL_TIM_COUNTER_UP:
    default:
        return TIM_COUNTERMODE_UP;
    }
}

/* 时钟分频（CKD）：对定时器内部时钟再分频，用于延长输入滤波/死区采样窗口，
 * 不改变计数频率。只支持 1/2/4，其它值按 1 处理。 */
static uint32_t stm32_tim_clock_division(uint8_t division)
{
    switch (division) {
    case 2U:
        return TIM_CLOCKDIVISION_DIV2;
    case 4U:
        return TIM_CLOCKDIVISION_DIV4;
    case 1U:
    default:
        return TIM_CLOCKDIVISION_DIV1;
    }
}

/* 把 1..4 的通道号映射为 TIM_CHANNEL_x；越界返回 0 由调用方判非法。
 * 只有 4 个比较/捕获通道，互补输出等扩展通道不在公共接口范围内。 */
static uint32_t stm32_tim_channel(uint32_t channel)
{
    switch (channel) {
    case 1U:
        return TIM_CHANNEL_1;
    case 2U:
        return TIM_CHANNEL_2;
    case 3U:
        return TIM_CHANNEL_3;
    case 4U:
        return TIM_CHANNEL_4;
    default:
        return 0U;
    }
}

/* 输入捕获预分频（ICPSC）：每 N 个有效边沿才记录一次捕获值，
 * 用于降低高频信号的中断/捕获频率。只支持 1/2/4/8。 */
static uint32_t stm32_tim_ic_prescaler(uint32_t prescaler)
{
    switch (prescaler) {
    case 2U:
        return TIM_ICPSC_DIV2;
    case 4U:
        return TIM_ICPSC_DIV4;
    case 8U:
        return TIM_ICPSC_DIV8;
    case 1U:
    default:
        return TIM_ICPSC_DIV1;
    }
}

/* 把定时器配置成基础计数/定时模式（不输出、不捕获）。
 * 句柄（含 Instance）须由板级预先填入；prescaler 与 period 直接写寄存器，
 * 计数频率 = 定时器时钟 / (prescaler + 1)，更新频率再除以 (period + 1)。
 * AutoReloadPreload 使能：ARR 在更新事件时才生效，运行中改 period 不会
 * 产生半个周期的毛刺。
 * 前提：定时器时钟已使能（由板级 HAL_TIM_Base_MspInit 完成）。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT / HAL_NOT_READY / HAL_ERROR。 */
int hal_tim_init(hal_tim_t *handle,
                            const hal_tim_config_t *config)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if ((htim == NULL) || (htim->Instance == NULL)) {
        return HAL_NOT_READY;
    }

    memset(&htim->Init, 0, sizeof(htim->Init));
    htim->Init.Prescaler = config->prescaler;
    htim->Init.CounterMode = stm32_tim_counter_mode(config->counter_mode);
    htim->Init.Period = config->period;
    htim->Init.ClockDivision = stm32_tim_clock_division(config->clock_division);
    htim->Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;

    if (HAL_TIM_Base_Init(htim) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 关闭定时器基础计数功能并复位句柄；不释放通道配置与引脚复用。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_tim_deinit(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim != NULL) {
        (void)HAL_TIM_Base_DeInit(htim);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 启动计数（置 CEN），不含中断；句柄状态改为 BUSY。
 * 返回 HAL_OK / HAL_NOT_READY / HAL_ERROR。 */
int hal_tim_start(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    if (HAL_TIM_Base_Start(htim) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/* 停止计数（清 CEN），计数器保持当前值，可再次 start 续计。
 * 返回 HAL_OK / HAL_NOT_READY。 */
int hal_tim_stop(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    (void)HAL_TIM_Base_Stop(htim);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 启动计数并使能更新中断（UIE），每次溢出进入 TIMx_IRQHandler。
 * 前提：对应定时器中断已在 NVIC 使能，且应用把 TIMx_IRQHandler 转发到
 * HAL_TIM_IRQHandler()。
 * 返回 HAL_OK / HAL_NOT_READY / HAL_ERROR。 */
int hal_tim_start_it(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    if (HAL_TIM_Base_Start_IT(htim) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/* 停止计数并关闭更新中断。
 * 返回 HAL_OK / HAL_NOT_READY。 */
int hal_tim_stop_it(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    (void)HAL_TIM_Base_Stop_IT(htim);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 修改自动重装值（ARR），写的是“周期-1”。
 * 因 ARR 预装载使能，新值在下一个更新事件生效，运行中修改不会截断当前周期；
 * 若当前计数值已超过新 ARR，则要等溢出后才按新周期运行。
 * 返回 HAL_OK / HAL_NOT_READY。 */
int hal_tim_set_period(hal_tim_t *handle,
                                  uint32_t period)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }

    htim->Init.Period = period;
    __HAL_TIM_SET_AUTORELOAD(htim, period);
    handle->config.period = period;
    return HAL_OK;
}

/*
 * 修改预分频（PSC）。
 * 返回：HAL_OK；未初始化返回 HAL_NOT_READY。
 * 说明：PSC 无预装载，写入后对后续计数立即生效，会改变计数/更新频率。
 */
int hal_tim_set_prescaler(hal_tim_t *handle,
                                     uint32_t prescaler)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }

    htim->Init.Prescaler = prescaler;
    __HAL_TIM_SET_PRESCALER(htim, prescaler);
    handle->config.prescaler = prescaler;
    return HAL_OK;
}

/* 直接写计数器 CNT，用于设定相位或清零计数。返回 HAL_OK / HAL_NOT_READY。 */
int hal_tim_set_counter(hal_tim_t *handle,
                                   uint32_t counter)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    __HAL_TIM_SET_COUNTER(htim, counter);
    return HAL_OK;
}

/* 读当前计数值 CNT；句柄无效返回 0。 */
uint32_t hal_tim_get_counter(hal_tim_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0U;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    return (uint32_t)__HAL_TIM_GET_COUNTER(htim);
}

/*
 * 求某定时器的实际计数时钟。
 * 返回：TIM1/TIM8 取 APB2，其余取 APB1；当 APB 预分频不为 1（PCLK != HCLK）
 *       时定时器时钟为 PCLK 的 2 倍。
 * 说明：PWM 频率计算必须用本函数，直接取 PCLK 会在分频时算错一倍。
 */
static uint32_t stm32_timer_clock(TIM_TypeDef *instance)
{
    uint32_t pclk;

#if defined(TIM8)
    if ((instance == TIM1) || (instance == TIM8)) {
        pclk = HAL_RCC_GetPCLK2Freq();
    } else {
        pclk = HAL_RCC_GetPCLK1Freq();
    }
#else
    if (instance == TIM1) {
        pclk = HAL_RCC_GetPCLK2Freq();
    } else {
        pclk = HAL_RCC_GetPCLK1Freq();
    }
#endif

    if (pclk != HAL_RCC_GetHCLKFreq()) {
        pclk *= 2U;
    }
    return pclk;
}

/*
 * 由目标频率反算 PSC/ARR（输出为寄存器值，已减 1）。
 * 参数：timer_clock - 定时器输入时钟；frequency - 目标 PWM 频率；
 *       prescaler/period - 输出寄存器值。
 * 说明：先把计数时钟降到约 1MHz 以提高占空比分辨率，再按频率算周期；
 *       PSC/ARR 均按 65536 上限钳位，频率过低时实际输出会高于目标值。
 */
static void stm32_pwm_calculate(uint32_t timer_clock, uint32_t frequency,
                             uint32_t *prescaler, uint32_t *period)
{
    uint32_t psc = timer_clock / 1000000U;
    uint32_t per;

    if (psc == 0U) {
        psc = 1U;
    }
    if (psc > 65536U) {
        psc = 65536U;
    }

    per = (timer_clock / psc) / frequency;
    if (per == 0U) {
        per = 1U;
    }
    if (per > 65536U) {
        per = 65536U;
    }

    *prescaler = psc - 1U;
    *period = per - 1U;
}

/*
 * 配置 PWM 通道：PWM1 模式、按万分比换算 CCR、设置输出极性。
 * 参数：handle - PWM 句柄（取 config.duty/polarity）；htim - 定时器句柄；
 *       channel - TIM_CHANNEL_x。
 * 返回：HAL_OK；其余为 ros_cube_status() 转换后的错误码。
 * 说明：duty 上限 10000（100%），CCR = (ARR+1) × duty / 10000。
 */
static int stm32_pwm_config_output(hal_pwm_t *handle,
                                          TIM_HandleTypeDef *htim,
                                          uint32_t channel)
{
    TIM_OC_InitTypeDef oc;
    uint32_t duty = HAL_MIN(handle->config.duty, 10000U);
    uint32_t period = htim->Init.Period + 1U;

    memset(&oc, 0, sizeof(oc));
    oc.OCMode = TIM_OCMODE_PWM1;
    oc.Pulse = (period * duty) / 10000U;
    oc.OCPolarity = (handle->config.polarity == HAL_PWM_POLARITY_LOW) ?
                    TIM_OCPOLARITY_LOW : TIM_OCPOLARITY_HIGH;
    oc.OCFastMode = TIM_OCFAST_DISABLE;

    return ros_cube_status(HAL_TIM_PWM_ConfigChannel(htim, &oc, channel));
}

/*
 * 初始化 PWM 输出通道。
 * 参数：config - id 选定时器（0..16 -> TIM1..TIM17）、channel 1..4、
 *       frequency 目标频率、duty 万分比（<=10000）、polarity 输出极性。
 * 返回：HAL_OK；参数非法 HAL_INVALID_PARAM；已初始化 HAL_ALREADY_INIT；
 *       Cube 初始化失败 HAL_ERROR。
 * 前提：TIMx 时钟与 GPIO 复用由板级 MspInit 完成；同一编号定时器不能与
 *       捕获/编码器同时使用（共用句柄表）。
 * 注意：channel 越界会被强制改为 1；duty 在本函数不钳位（由配置输出钳位）。
 */
int hal_pwm_init(hal_pwm_t *handle,
                            const hal_pwm_config_t *config)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;
    uint32_t prescaler;
    uint32_t period;

    if ((handle == NULL) || (config == NULL) || (config->frequency == 0U) ||
        (config->duty > 10000U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }
    handle->config = *config;
    if ((handle->config.channel < 1U) || (handle->config.channel > 4U)) {
        handle->config.channel = 1U;
    }

    htim = stm32_pwm_instance(config->id);
    if (htim == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.instance = htim;

    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }

    stm32_pwm_calculate(stm32_timer_clock(htim->Instance), config->frequency,
                     &prescaler, &period);

    memset(&htim->Init, 0, sizeof(htim->Init));
    htim->Init.Prescaler = prescaler;
    htim->Init.CounterMode = TIM_COUNTERMODE_UP;
    htim->Init.Period = period;
    htim->Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    htim->Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;

    if (HAL_TIM_PWM_Init(htim) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    if (stm32_pwm_config_output(handle, htim, channel) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 停止 PWM 通道并反初始化定时器，状态置 RESET。
 * 返回：HAL_OK；handle 为 NULL 返回 HAL_INVALID_PARAM。
 * 说明：不释放 GPIO 复用与定时器时钟。
 */
int hal_pwm_deinit(hal_pwm_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim != NULL) {
        channel = stm32_tim_channel(handle->config.channel);
        if (channel != 0U) {
            (void)HAL_TIM_PWM_Stop(htim, channel);
        }
        (void)HAL_TIM_PWM_DeInit(htim);
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 启动 PWM 输出（使能比较通道与计数器）。
 * 返回：HAL_OK 并置 BUSY；未初始化 HAL_NOT_READY；通道非法
 *       HAL_INVALID_PARAM；Cube 失败 HAL_ERROR。
 */
int hal_pwm_start(hal_pwm_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }
    if (HAL_TIM_PWM_Start(htim, channel) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/* 停止 PWM 输出（关闭比较通道），状态回到 READY。返回 HAL_OK / HAL_NOT_READY / HAL_INVALID_PARAM。 */
int hal_pwm_stop(hal_pwm_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }
    (void)HAL_TIM_PWM_Stop(htim, channel);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 运行中修改 PWM 频率：重算 PSC/ARR 并重新初始化时基与通道。
 * 返回：HAL_OK；参数/状态非法或 Cube 失败返回对应错误码。
 * 注意：内部先停通道再重配，若此前正在输出（BUSY），完成后自动重启；
 *       重配期间输出会短暂中断，驱动电机等场景需评估影响。
 */
int hal_pwm_set_frequency(hal_pwm_t *handle,
                                     uint32_t frequency)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;
    uint32_t prescaler;
    uint32_t period;
    bool running;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET) ||
        (frequency == 0U)) {
        return HAL_INVALID_PARAM;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }

    running = (handle->base.state == HAL_STATE_BUSY);
    (void)HAL_TIM_PWM_Stop(htim, channel);

    stm32_pwm_calculate(stm32_timer_clock(htim->Instance), frequency,
                     &prescaler, &period);
    htim->Init.Prescaler = prescaler;
    htim->Init.Period = period;
    if (HAL_TIM_PWM_Init(htim) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config.frequency = frequency;
    if (stm32_pwm_config_output(handle, htim, channel) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    if (running) {
        (void)HAL_TIM_PWM_Start(htim, channel);
        handle->base.state = HAL_STATE_BUSY;
    } else {
        handle->base.state = HAL_STATE_READY;
    }
    return HAL_OK;
}

/*
 * 修改占空比（万分比，>10000 时钳位到 100%）。
 * 返回：HAL_OK；未初始化 HAL_NOT_READY；通道非法 HAL_INVALID_PARAM。
 * 说明：直接写 CCR，下一个周期生效；只改占空比不会重配时基，开销最小。
 */
int hal_pwm_set_duty(hal_pwm_t *handle, uint32_t duty)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;
    uint32_t compare;
    uint32_t period;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    if (duty > 10000U) {
        duty = 10000U;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }

    period = htim->Init.Period + 1U;
    compare = (period * duty) / 10000U;
    __HAL_TIM_SET_COMPARE(htim, channel, compare);
    handle->config.duty = duty;
    return HAL_OK;
}

/*
 * 修改输出极性（高有效/低有效），会重写通道配置。
 * 返回：HAL_OK / HAL_NOT_READY / HAL_INVALID_PARAM / Cube 转换后的错误码。
 * 注意：重写通道时会按当前 duty 重新计算 CCR，不会停止计数器。
 */
int hal_pwm_set_polarity(hal_pwm_t *handle,
                                    hal_pwm_polarity_e polarity)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_tim_channel(handle->config.channel);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }

    handle->config.polarity = polarity;
    return stm32_pwm_config_output(handle, htim, channel);
}

/*
 * 取输入捕获通道。
 * 说明：当前实现固定使用 TIM_CHANNEL_1（handle 参数未参与选择），
 *       因此每个定时器只能配置一路捕获；返回 0 表示 handle 为空。
 */
static uint32_t stm32_capture_channel(hal_capture_t *handle)
{
    if (handle == NULL) {
        return 0U;
    }
    return stm32_tim_channel(1U);
}

/*
 * 初始化输入捕获通道（通道固定为 1）。
 * 参数：config - edge 捕获边沿、prescaler 捕获预分频（1/2/4/8）、filter 0..15。
 * 返回：HAL_OK；参数/句柄非法、已初始化或 Cube 失败返回对应错误码。
 * 前提：handle->base.instance 已由板级填好 Instance，且 TIMx 时钟已使能。
 * 说明：ARR 固定 0xFFFF、PSC=0，捕获值即定时器计数；滤波档位越大抗抖越强，
 *       但会限制可捕获的最高频率。
 */
int hal_capture_init(hal_capture_t *handle,
                                const hal_capture_config_t *config)
{
    TIM_HandleTypeDef *htim;
    TIM_IC_InitTypeDef ic;
    uint32_t channel;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if ((htim == NULL) || (htim->Instance == NULL)) {
        return HAL_NOT_READY;
    }
    channel = stm32_capture_channel(handle);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }

    memset(&htim->Init, 0, sizeof(htim->Init));
    htim->Init.Prescaler = 0U;
    htim->Init.CounterMode = TIM_COUNTERMODE_UP;
    htim->Init.Period = 0xFFFFU;
    htim->Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    htim->Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;

    if (HAL_TIM_IC_Init(htim) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    memset(&ic, 0, sizeof(ic));
    switch (config->edge) {
    case HAL_CAPTURE_FALLING:
        ic.ICPolarity = TIM_ICPOLARITY_FALLING;
        break;
    case HAL_CAPTURE_BOTH:
        ic.ICPolarity = TIM_ICPOLARITY_BOTHEDGE;
        break;
    case HAL_CAPTURE_RISING:
    default:
        ic.ICPolarity = TIM_ICPOLARITY_RISING;
        break;
    }
    ic.ICSelection = TIM_ICSELECTION_DIRECTTI;
    ic.ICPrescaler = stm32_tim_ic_prescaler(config->prescaler);
    ic.ICFilter = (uint32_t)(config->filter & 0x0FU);

    if (HAL_TIM_IC_ConfigChannel(htim, &ic, channel) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 启动捕获（轮询方式，不开中断）。返回 HAL_OK 并置 BUSY / HAL_NOT_READY / HAL_INVALID_PARAM / HAL_ERROR。 */
int hal_capture_start(hal_capture_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_capture_channel(handle);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }
    if (HAL_TIM_IC_Start(htim, channel) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/*
 * 停止捕获，状态回到 READY。
 * 说明：内部调用 HAL_TIM_IC_Stop_IT，对轮询方式启动的通道同样能关闭 CCx
 *       中断使能，代价是多清一次中断位。
 */
int hal_capture_stop(hal_capture_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_capture_channel(handle);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }
    (void)HAL_TIM_IC_Stop_IT(htim, channel);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 以捕获中断方式启动（每次捕获触发 CCx 回调）。
 * 返回：HAL_OK 并置 BUSY / HAL_NOT_READY / HAL_INVALID_PARAM / HAL_ERROR。
 * 前提：NVIC 已使能 TIMx 中断，且 TIMx_IRQHandler 转发到 HAL_TIM_IRQHandler()。
 */
int hal_capture_start_it(hal_capture_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    channel = stm32_capture_channel(handle);
    if (channel == 0U) {
        return HAL_INVALID_PARAM;
    }
    if (HAL_TIM_IC_Start_IT(htim, channel) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/* 读最近一次捕获值（CCR）；句柄或通道无效返回 0。 */
uint32_t hal_capture_get_value(hal_capture_t *handle)
{
    TIM_HandleTypeDef *htim;
    uint32_t channel;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0U;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    channel = stm32_capture_channel(handle);
    if (channel == 0U) {
        return 0U;
    }
    return HAL_TIM_ReadCapturedValue(htim, channel);
}

/*
 * 初始化正交编码器接口。
 * 参数：config - mode 计数模式（TI1/TI2/TI12）、filter 0..15、reverse 反向、
 *       period 计数上限（0 表示 0xFFFF）。
 * 返回：HAL_OK；参数/句柄非法、已初始化或 Cube 失败返回对应错误码。
 * 前提：两路编码器输入已由板级配置为 TIMx_CH1/CH2 复用。
 * 说明：PSC 固定 0，计数直接来自边沿；period 钳到 16 位，溢出后回绕；
 *       TI12 模式为四倍频计数，方向由硬件根据两相相位自动判定。
 */
int hal_encoder_init(hal_encoder_t *handle,
                                const hal_encoder_config_t *config)
{
    TIM_HandleTypeDef *htim;
    TIM_Encoder_InitTypeDef encoder;
    uint32_t polarity;
    uint32_t period;

    if ((handle == NULL) || (config == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if ((htim == NULL) || (htim->Instance == NULL)) {
        return HAL_NOT_READY;
    }

    period = (config->period == 0U) ? 0xFFFFU : config->period;
    if (period > 0xFFFFU) {
        period = 0xFFFFU;
    }

    memset(&htim->Init, 0, sizeof(htim->Init));
    htim->Init.Prescaler = 0U;
    htim->Init.CounterMode = TIM_COUNTERMODE_UP;
    htim->Init.Period = period;
    htim->Init.ClockDivision = TIM_CLOCKDIVISION_DIV1;
    htim->Init.AutoReloadPreload = TIM_AUTORELOAD_PRELOAD_ENABLE;

    polarity = config->reverse ? TIM_ICPOLARITY_FALLING : TIM_ICPOLARITY_RISING;

    memset(&encoder, 0, sizeof(encoder));
    switch (config->mode) {
    case HAL_ENCODER_MODE_TI1:
        encoder.EncoderMode = TIM_ENCODERMODE_TI1;
        break;
    case HAL_ENCODER_MODE_TI2:
        encoder.EncoderMode = TIM_ENCODERMODE_TI2;
        break;
    case HAL_ENCODER_MODE_TI12:
    default:
        encoder.EncoderMode = TIM_ENCODERMODE_TI12;
        break;
    }
    encoder.IC1Polarity = polarity;
    encoder.IC1Prescaler = TIM_ICPSC_DIV1;
    encoder.IC1Filter = (uint32_t)(config->filter & 0x0FU);
    encoder.IC2Polarity = polarity;
    encoder.IC2Prescaler = TIM_ICPSC_DIV1;
    encoder.IC2Filter = (uint32_t)(config->filter & 0x0FU);

    if (HAL_TIM_Encoder_Init(htim, &encoder) != HAL_OK) {
        handle->base.state = HAL_STATE_ERROR;
        return HAL_ERROR;
    }

    handle->config = *config;
    handle->config.period = period;
    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 启动编码器计数（双通道）。返回 HAL_OK 并置 BUSY / HAL_NOT_READY / HAL_ERROR。 */
int hal_encoder_start(hal_encoder_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    if (HAL_TIM_Encoder_Start(htim, TIM_CHANNEL_ALL) == HAL_OK) {
        handle->base.state = HAL_STATE_BUSY;
        return HAL_OK;
    }
    return HAL_ERROR;
}

/* 停止编码器计数，状态回到 READY。返回 HAL_OK / HAL_NOT_READY。 */
int hal_encoder_stop(hal_encoder_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    (void)HAL_TIM_Encoder_Stop(htim, TIM_CHANNEL_ALL);
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 读编码器计数值（CNT，按有符号解释）；句柄无效返回 0。 */
int32_t hal_encoder_get_count(hal_encoder_t *handle)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.instance == NULL)) {
        return 0;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    return (int32_t)__HAL_TIM_GET_COUNTER(htim);
}

/* 写编码器计数值（可用于清零/设零点）。返回 HAL_OK / HAL_NOT_READY。 */
int hal_encoder_set_count(hal_encoder_t *handle,
                                     int32_t count)
{
    TIM_HandleTypeDef *htim;

    if ((handle == NULL) || (handle->base.state == HAL_STATE_RESET)) {
        return HAL_NOT_READY;
    }
    htim = (TIM_HandleTypeDef *)handle->base.instance;
    if (htim == NULL) {
        return HAL_NOT_READY;
    }
    __HAL_TIM_SET_COUNTER(htim, (uint32_t)count);
    return HAL_OK;
}


#endif /* ROS_STM32_H7 */
