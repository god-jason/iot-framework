/*
 * PC 主机平台（Host PC Platform）
 *
 * 该文件在 PC 上以纯软件方式实现 PORT 公共 API，不做运行时 ops 分发。
 * 所有外设状态保存在静态内存中，便于单元测试通过 pc.h 注入数据。
 * 不进行任何动态内存分配。
 *
 * UART 模拟见 pc_uart.c：UART1 映射标准输入输出，UART2..N 为虚拟串口。
 */

#include "pc.h"

#include <string.h>

/* ============================== 常量与私有状态 ============================== */

/*
 * GPIO 模拟容量：16 个端口 × 32 引脚，正好覆盖引脚编码的全部位宽。
 * 用二维静态数组按 (port, index) 直接寻址，省去额外的映射表。
 */
#define PC_GPIO_PORTS      16U
#define PC_GPIO_PINS       32U


/*
 * CAN 模拟最多 4 个控制器；每个控制器 16 帧环形接收队列、16 个滤波器。
 * 队列满时由注入接口丢弃最旧帧，保证新数据总能入队。
 */
#define PC_CAN_MAX         4
#define PC_CAN_QUEUE       16
#define PC_CAN_FILTERS     16

/* I2S 回环缓冲容量：传输超过该长度时截断，模拟发送 FIFO 有限。 */
#define PC_I2S_BUF_SIZE    1024U

/* ADC/DAC 模拟通道上限；ADC 值、量程上限与 DAC 输出均按该容量静态分配。 */
#define PC_ADC_CHANNELS    32U
#define PC_DAC_CHANNELS    8U

/* RTOS 同步对象容量上限：本文件未直接使用，保留以与 PORT 公共约定一致。 */
#define PC_MUTEX_MAX       8
#define PC_SEM_MAX         8

/* 各外设实例上限：定时器/捕获/编码器/CRC 等上下文数组都按此静态分配。 */
#define PC_I2S_MAX         4
#define PC_TIM_MAX         4
#define PC_CAPTURE_MAX     4
#define PC_ENCODER_MAX     4
#define PC_CRC_MAX         4

/*
 * 模拟 64KB 片内 Flash，擦除粒度 1KB（贴近常见 MCU 页大小）。
 * 实际擦除不强制按页对齐，方便测试只擦一小段。
 */
#define PC_FLASH_SIZE      (64U * 1024U)
#define PC_FLASH_ERASE     1024U

/* SD 卡按 512B 定长块组织，容量固定为 4MB。 */
#define PC_SDIO_BLOCK_SIZE 512U
#define PC_SDIO_BLOCKS     (4U * 1024U * 1024U / PC_SDIO_BLOCK_SIZE)

/* 单帧发送缓冲上限，覆盖以太网最大帧并留余量。 */
#define PC_ETH_FRAME_MAX   2048U

/* ------------------------------ GPIO / EXTI ------------------------------ */

typedef struct {
    bool initialized;
    hal_gpio_mode_e mode;
    hal_gpio_pull_e pull;
    hal_gpio_level_e level;
} pc_gpio_t;

static pc_gpio_t s_gpio[PC_GPIO_PORTS][PC_GPIO_PINS];

typedef struct {
    bool initialized;
    bool enabled;
    hal_exti_config_t config;
} pc_exti_t;

static pc_exti_t s_exti[PC_GPIO_PORTS][PC_GPIO_PINS];

/* ------------------------------ I2C ------------------------------ */

static uint8_t s_i2c_mem[256][256];
static uint8_t s_i2c_reg;

/* ------------------------------ I2S ------------------------------ */

static uint8_t s_i2s_buf[PC_I2S_BUF_SIZE];
static size_t s_i2s_len;

/* ------------------------------ CAN ------------------------------ */

typedef struct {
    bool used;
    const void *owner;
    hal_can_frame_t queue[PC_CAN_QUEUE];
    uint32_t head;
    uint32_t count;
    hal_can_filter_t filters[PC_CAN_FILTERS];
    uint32_t filter_count;
} pc_can_ctx_t;

static pc_can_ctx_t s_can[PC_CAN_MAX];

/* ------------------------------ ADC / DAC ------------------------------ */

static uint32_t s_adc_value[PC_ADC_CHANNELS];
static uint32_t s_adc_max[PC_ADC_CHANNELS];
static uint32_t s_dac_value[PC_DAC_CHANNELS];

/* ------------------------------ TIM / CAPTURE / ENCODER ------------------------------ */

typedef struct {
    bool used;
    const void *owner;
    uint32_t counter;
    bool started;
} pc_tim_ctx_t;

static pc_tim_ctx_t s_tim[PC_TIM_MAX];

typedef struct {
    bool used;
    const void *owner;
    uint32_t value;
} pc_capture_ctx_t;

static pc_capture_ctx_t s_capture[PC_CAPTURE_MAX];

typedef struct {
    bool used;
    const void *owner;
    int32_t count;
} pc_encoder_ctx_t;

static pc_encoder_ctx_t s_encoder[PC_ENCODER_MAX];

/* ------------------------------ WDG ------------------------------ */

static uint32_t s_wdg_refresh_count;
static bool s_wdg_reset_flag;

/* ------------------------------ RTC ------------------------------ */

static hal_rtc_time_t s_rtc_time;

typedef struct {
    bool enabled;
    bool fired;
    hal_rtc_time_t time;
    hal_rtc_alarm_callback_t callback;
    void *user_data;
} pc_rtc_alarm_t;

static pc_rtc_alarm_t s_rtc_alarm[2];

/* ------------------------------ FLASH ------------------------------ */

static uint8_t s_flash[PC_FLASH_SIZE];
static bool s_flash_ready;

/* ------------------------------ CRC ------------------------------ */

typedef struct {
    bool used;
    const void *owner;
    uint32_t state;
} pc_crc_ctx_t;

static pc_crc_ctx_t s_crc[PC_CRC_MAX];

/* ------------------------------ RNG ------------------------------ */

#define PC_RNG_SEED 0x12345678U
static uint32_t s_rng_state = PC_RNG_SEED;

/* ------------------------------ PWR ------------------------------ */

static hal_pwr_status_t s_pwr_status;

/* ------------------------------ QSPI ------------------------------ */

static bool s_qspi_mapped;

/* ------------------------------ SDIO ------------------------------ */

static uint8_t s_sdio[PC_SDIO_BLOCK_SIZE * PC_SDIO_BLOCKS];

/* ------------------------------ USB ------------------------------ */

static bool s_usb_started;
static bool s_usb_connected;

/* ------------------------------ ETH ------------------------------ */

static bool s_eth_started;
static uint8_t s_eth_frame[PC_ETH_FRAME_MAX];
static size_t s_eth_len;

/* ============================== 通用辅助 ============================== */

/*
 * 校验引脚编码是否落在模拟数组范围内。
 * 所有 GPIO/EXTI 入口都先做该检查，否则越界索引会破坏静态数组。
 */
static bool pc_gpio_valid(uint16_t pin)
{
    return HAL_PIN_GET_PORT(pin) < PC_GPIO_PORTS &&
           HAL_PIN_GET_INDEX(pin) < PC_GPIO_PINS;
}

/*
 * 统一的句柄就绪化：只改 state/error，不触碰任何硬件寄存器。
 * PC 上没有真实启动时序，初始化成功即视为设备处于 READY。
 */
static void pc_handle_ready(hal_handle_base_t *base, hal_state_e state)
{
    base->state = state;
    base->error = HAL_OK;
}

/*
 * 统一反初始化语义：回到 RESET 并清错。
 * 后续业务 API 依赖 RESET 判定返回 HAL_NOT_READY，因此这里必须置位。
 */
static void pc_handle_deinit(hal_handle_base_t *base)
{
    base->state = HAL_STATE_RESET;
    base->error = HAL_OK;
}

/* ============================== 平台注册 ============================== */

/*
 * 平台级初始化在 PC 上是空操作：没有时钟树、引脚复用需要配置。
 * 恒返回 HAL_OK，保证上层可以无分支地调用统一入口。
 */
static int pc_platform_init(void)
{
    return HAL_OK;
}

/* 平台级反初始化同样为空操作，保留入口以维持对称性。 */
static int pc_platform_deinit(void)
{
    return HAL_OK;
}

/* PORT 公共入口，委托平台实现；该层用于隐藏具体平台细节。 */
int hal_init(void)
{
    return pc_platform_init();
}

/* PORT 公共入口，与 hal_init 对称。 */
int hal_deinit(void)
{
    return pc_platform_deinit();
}

/*
 * 填充 MCU 描述信息。时钟/Flash/SRAM 为固定假值，仅用于上层打印与尺寸换算。
 * info 为 NULL 返回 HAL_INVALID_PARAM；成功时先清零避免残留字段。
 */
int hal_get_info(hal_mcu_info_t *info)
{
    if (info == NULL) {
        return HAL_INVALID_PARAM;
    }
    memset(info, 0, sizeof(*info));
    info->family = HAL_MCU_PC;
    info->model = 1;
    info->revision = 1;
    info->core_clock = 72000000U;
    info->ahb_clock = 72000000U;
    info->apb1_clock = 36000000U;
    info->apb2_clock = 72000000U;
    info->flash_size = 1024U * 1024U;
    info->sram_size = 512U * 1024U;
    return HAL_OK;
}

/* ============================== 核心 ============================== */

/*
 * 按设备类型返回能力位图（DMA/IT/IDLE 检波等）。
 * GPIO 恒为 0（PC 无对应硬件能力）并提前返回；
 * 其它类型在实例号 >= 8 时返回 0，避免上层按能力使用不存在的实例。
 */
uint32_t hal_get_capabilities(hal_device_type_e type, uint8_t instance)
{
    uint32_t caps;

    switch (type) {
    case HAL_DEVICE_GPIO:
        return (instance < PC_GPIO_PORTS) ? 0U : 0U;
    case HAL_DEVICE_UART:
        caps = HAL_CAP_DMA | HAL_CAP_IT | HAL_CAP_IDLE_DETECT;
        break;
    case HAL_DEVICE_SPI:
        caps = HAL_CAP_DMA | HAL_CAP_IT;
        break;
    case HAL_DEVICE_I2C:
        caps = HAL_CAP_DMA | HAL_CAP_IT;
        break;
    case HAL_DEVICE_CAN:
        caps = HAL_CAP_IT;
        break;
    case HAL_DEVICE_ADC:
        caps = HAL_CAP_DMA | HAL_CAP_IT;
        break;
    case HAL_DEVICE_DAC:
        caps = HAL_CAP_DMA;
        break;
    case HAL_DEVICE_PWM:
        caps = 0U;
        break;
    case HAL_DEVICE_TIMER:
        caps = HAL_CAP_IT;
        break;
    case HAL_DEVICE_FLASH:
        caps = 0U;
        break;
    case HAL_DEVICE_USB:
        caps = 0U;
        break;
    case HAL_DEVICE_ETH:
        caps = HAL_CAP_DMA | HAL_CAP_IT;
        break;
    default:
        return 0U;
    }
    if (instance >= 8U) {
        return 0U;
    }
    return caps;
}

/* ============================== CLOCK / PIN ============================== */

static uint32_t s_clock_freq[6];

/*
 * 不驱动真实 PLL，只把目标频率拆分到各总线：
 * APB1 二分频，其余与核心同频。pll_frequency 为 0 时回退 frequency。
 * 结果供上层计算波特率、定时器分频等。
 */
int hal_clock_init(const hal_clock_config_t *config)
{
    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_clock_freq[HAL_CLOCK_CORE] = (config->pll_frequency != 0U) ?
                                    config->pll_frequency : config->frequency;
    s_clock_freq[HAL_CLOCK_AHB] = s_clock_freq[HAL_CLOCK_CORE];
    s_clock_freq[HAL_CLOCK_APB1] = s_clock_freq[HAL_CLOCK_CORE] / 2U;
    s_clock_freq[HAL_CLOCK_APB2] = s_clock_freq[HAL_CLOCK_CORE];
    s_clock_freq[HAL_CLOCK_APB3] = s_clock_freq[HAL_CLOCK_CORE];
    s_clock_freq[HAL_CLOCK_APB4] = s_clock_freq[HAL_CLOCK_CORE];
    return HAL_OK;
}

/* 越界总线号返回 0，避免读数组越界；未初始化时所有频率自然为 0。 */
uint32_t hal_clock_get_frequency(hal_clock_bus_e bus)
{
    if ((uint32_t)bus >= HAL_ARRAY_SIZE(s_clock_freq)) {
        return 0U;
    }
    return s_clock_freq[bus];
}

/* PC 无门控时钟，仅校验参数后返回成功，保证上层时钟开关代码可移植。 */
int hal_clock_enable(void *peripheral)
{
    if (peripheral == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 与 hal_clock_enable 对称，无实际操作。 */
int hal_clock_disable(void *peripheral)
{
    if (peripheral == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 引脚复用配置在 PC 上无实际意义，仅校验配置非空且引脚编码有效。 */
int hal_pin_init(const hal_pin_config_t *config)
{
    if (config == NULL || !pc_gpio_valid(config->pin)) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 仅校验引脚编码，不做状态清理（复用配置本就未保存）。 */
int hal_pin_deinit(uint16_t pin)
{
    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* ============================== GPIO ============================== */

/*
 * 保存引脚模式/上下拉/电平。只有输出模式才采用 initial_level，
 * 输入模式强制 LOW，避免读出未定义电平。
 */
int hal_gpio_init(uint16_t pin, const hal_gpio_config_t *config)
{
    pc_gpio_t *gpio;

    if (config == NULL || !pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    gpio = &s_gpio[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    gpio->initialized = true;
    gpio->mode = config->mode;
    gpio->pull = config->pull;
    gpio->level = (config->mode == HAL_GPIO_MODE_OUTPUT) ?
                  config->initial_level : HAL_GPIO_LOW;
    return HAL_OK;
}

/* 复位为输入浮空、低电平，等价于硬件复位后的默认状态。 */
int hal_gpio_deinit(uint16_t pin)
{
    pc_gpio_t *gpio;

    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    gpio = &s_gpio[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    gpio->initialized = false;
    gpio->mode = HAL_GPIO_MODE_INPUT;
    gpio->pull = HAL_GPIO_NOPULL;
    gpio->level = HAL_GPIO_LOW;
    return HAL_OK;
}

/*
 * 写引脚电平。先校验编码与电平枚举，非法值不落地，
 * 防止上层传错枚举污染模拟状态。
 */
int hal_gpio_write(uint16_t pin, hal_gpio_level_e level)
{
    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    if (level != HAL_GPIO_LOW && level != HAL_GPIO_HIGH) {
        return HAL_INVALID_PARAM;
    }
    s_gpio[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)].level = level;
    return HAL_OK;
}

/*
 * 返回最近一次写入（或测试注入）的电平。
 * PC 模拟没有外部驱动，读回值即内部保存的状态。
 */
int hal_gpio_read(uint16_t pin, hal_gpio_level_e *level)
{
    if (level == NULL || !pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    *level = s_gpio[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)].level;
    return HAL_OK;
}

/* 高低电平翻转，常用于点灯/心跳测试。 */
int hal_gpio_toggle(uint16_t pin)
{
    pc_gpio_t *gpio;

    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    gpio = &s_gpio[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    gpio->level = (gpio->level == HAL_GPIO_HIGH) ? HAL_GPIO_LOW : HAL_GPIO_HIGH;
    return HAL_OK;
}

/* hal_gpio_write(pin, HIGH) 的便捷包装。 */
int hal_gpio_set(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_HIGH);
}

/* hal_gpio_write(pin, LOW) 的便捷包装。 */
int hal_gpio_reset(uint16_t pin)
{
    return hal_gpio_write(pin, HAL_GPIO_LOW);
}

/* ============================== EXTI ============================== */

/*
 * 保存 EXTI 配置并立即置为使能态，模拟配置完成后中断线即可工作。
 * PC 上不会产生真实边沿，需测试调用 ros_pc_exti_trigger 注入。
 */
int hal_exti_init(uint16_t pin, const hal_exti_config_t *config)
{
    pc_exti_t *exti;

    if (config == NULL || !pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    exti = &s_exti[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    exti->config = *config;
    exti->initialized = true;
    exti->enabled = true;
    return HAL_OK;
}

/* 未初始化就使能返回 HAL_NOT_READY，模拟中断线尚未配置的情况。 */
int hal_exti_enable(uint16_t pin)
{
    pc_exti_t *exti;

    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    exti = &s_exti[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    if (!exti->initialized) {
        return HAL_NOT_READY;
    }
    exti->enabled = true;
    return HAL_OK;
}

/* 只清使能位，保留配置，便于之后再次 enable。 */
int hal_exti_disable(uint16_t pin)
{
    pc_exti_t *exti;

    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    exti = &s_exti[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    exti->enabled = false;
    return HAL_OK;
}

/* PC 上没有挂起位，只做编码校验，保持 API 语义完整。 */
int hal_exti_clear(uint16_t pin)
{
    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 整体清零，回调与配置一并失效。 */
int hal_exti_deinit(uint16_t pin)
{
    pc_exti_t *exti;

    if (!pc_gpio_valid(pin)) {
        return HAL_INVALID_PARAM;
    }
    exti = &s_exti[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    memset(exti, 0, sizeof(*exti));
    return HAL_OK;
}

/* ============================== DMA ============================== */

/*
 * 仅保存配置并置 READY。PC 无真实 DMA 控制器，
 * 传输在 hal_dma_start 中同步 memcpy 完成。
 */
int hal_dma_init(hal_dma_t *handle, const hal_dma_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 回到 RESET 态，后续 start 会因状态检查而失败。 */
int hal_dma_deinit(hal_dma_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 只支持内存到内存方向，其它方向返回 HAL_NOT_SUPPORTED，
 * 避免上层误以为外设 DMA 真的生效。
 * length 为 0 视为空传输仍回调；src/dst 为空且 length>0 属参数错误。
 * 拷贝立即完成并同步触发 COMPLETE，模拟传输无等待。
 */
int hal_dma_start(hal_dma_t *handle, uintptr_t src, uintptr_t dst, size_t length)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (handle->config.direction != HAL_DMA_MEMORY_TO_MEMORY) {
        return HAL_NOT_SUPPORTED;
    }
    if (length > 0U) {
        if (src == 0U || dst == 0U) {
            return HAL_INVALID_PARAM;
        }
        memcpy((void *)dst, (const void *)src, length);
    }
    handle->base.state = HAL_STATE_READY;
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/* 中止后回到 READY，不产生事件（传输本就是同步完成）。 */
int hal_dma_stop(hal_dma_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 用 SUSPENDED 状态表达挂起；PC 没有真实暂停点，仅做状态标记。 */
int hal_dma_suspend(hal_dma_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_SUSPENDED;
    return HAL_OK;
}

/* 恢复为 READY，与挂起状态对应。 */
int hal_dma_resume(hal_dma_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 同步传输立即完成，剩余字节恒为 0。 */
size_t hal_dma_get_remaining(hal_dma_t *handle)
{
    HAL_UNUSED(handle);
    return 0U;
}

/* ============================== SPI ============================== */

/*
 * 记录配置，并用 id+1 编码 base.instance（非 NULL），
 * 便于上层区分实例，与 UART 的内部编码约定保持一致。
 */
int hal_spi_init(hal_spi_t *handle, const hal_spi_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    handle->base.instance = (void *)(uintptr_t)(config->id + 1U);
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态，配置保留不做清理。 */
int hal_spi_deinit(hal_spi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* PC 上发送为丢弃语义：只校验参数与状态，不做真实移位；timeout 未使用。 */
int hal_spi_transmit(hal_spi_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    return HAL_OK;
}

/* 没有外部从机，接收缓冲清零，保证上层读到的数据是确定的。 */
int hal_spi_receive(hal_spi_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    if (length > 0U) {
        memset(data, 0, length);
    }
    return HAL_OK;
}

/*
 * 全双工退化为回环拷贝：rx = tx，方便上层协议在 PC 上自测。
 * length 为 0 直接成功；tx/rx 任一为空且 length>0 返回参数错误。
 */
int hal_spi_transfer(hal_spi_t *handle, const void *tx_data,
                                void *rx_data, size_t length, uint32_t timeout)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }
    if (tx_data == NULL || rx_data == NULL) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    memcpy(rx_data, tx_data, length);
    return HAL_OK;
}

/* DMA 变体复用阻塞发送（timeout=永久），PC 上无异步语义。 */
int hal_spi_transmit_dma(hal_spi_t *handle, const void *data, size_t length)
{
    return hal_spi_transmit(handle, data, length, HAL_TIMEOUT_FOREVER);
}

/* DMA 变体复用阻塞接收。 */
int hal_spi_receive_dma(hal_spi_t *handle, void *data, size_t length)
{
    return hal_spi_receive(handle, data, length, HAL_TIMEOUT_FOREVER);
}

/* DMA 变体复用回环传输。 */
int hal_spi_transfer_dma(hal_spi_t *handle, const void *tx_data,
                                    void *rx_data, size_t length)
{
    return hal_spi_transfer(handle, tx_data, rx_data, length, HAL_TIMEOUT_FOREVER);
}

/* 只更新配置中的波特率，不做真实分频；句柄需已初始化。 */
int hal_spi_set_speed(hal_spi_t *handle, uint32_t baudrate)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->config.baudrate = baudrate;
    return HAL_OK;
}

/* 把状态拉回 READY，模拟中止后控制器空闲。 */
int hal_spi_abort(hal_spi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 句柄为空返回 RESET，避免解引用空指针。 */
hal_state_e hal_spi_get_state(hal_spi_t *handle)
{
    if (handle == NULL) {
        return HAL_STATE_RESET;
    }
    return handle->base.state;
}

/* ============================== I2C ============================== */

/*
 * 地址粗校验：7 位/10 位地址都允许（<=0xFF），
 * 真正的 7 位“有无设备”判断放在 hal_i2c_is_device_ready 中。
 */
static bool pc_i2c_addr_valid(uint16_t address)
{
    return address <= 0xFFU;
}

/* 保存配置，id+1 编码实例标识（同 SPI 约定）。 */
int hal_i2c_init(hal_i2c_t *handle, const hal_i2c_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    handle->base.instance = (void *)(uintptr_t)(config->id + 1U);
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态。 */
int hal_i2c_deinit(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 无真实从机模型，写操作按“寄存器地址 + 数据”解释：
 * 首字节作为起始寄存器号存入 s_i2c_reg，其余按自增地址写入
 * s_i2c_mem[address][reg]，从而与读操作共享同一份内存模型。
 */
int hal_i2c_master_transmit(hal_i2c_t *handle, uint16_t address,
                                       const uint8_t *data, size_t length, uint32_t timeout)
{
    size_t i;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (!pc_i2c_addr_valid(address)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    if (length == 0U) {
        return HAL_OK;
    }
    s_i2c_reg = data[0];
    for (i = 1U; i < length; i++) {
        s_i2c_mem[address][s_i2c_reg & 0xFFU] = data[i];
        s_i2c_reg = (uint8_t)((s_i2c_reg + 1U) & 0xFFU);
    }
    return HAL_OK;
}

/*
 * 从 s_i2c_reg 指向的单元开始连续读出，并推进寄存器指针，
 * 模拟从机支持地址自增。
 */
int hal_i2c_master_receive(hal_i2c_t *handle, uint16_t address,
                                      uint8_t *data, size_t length, uint32_t timeout)
{
    size_t i;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (!pc_i2c_addr_valid(address)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    for (i = 0U; i < length; i++) {
        data[i] = s_i2c_mem[address][s_i2c_reg & 0xFFU];
        s_i2c_reg = (uint8_t)((s_i2c_reg + 1U) & 0xFFU);
    }
    return HAL_OK;
}

/*
 * 先写后读。任一阶段失败立即返回其错误码，
 * 避免“部分成功”被上层当成整体成功。
 */
int hal_i2c_master_transfer(hal_i2c_t *handle, uint16_t address,
                                       const uint8_t *tx_data, size_t tx_length,
                                       uint8_t *rx_data, size_t rx_length, uint32_t timeout)
{
    int status;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (tx_length > 0U && tx_data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (rx_length > 0U && rx_data == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (tx_length > 0U) {
        status = hal_i2c_master_transmit(handle, address, tx_data, tx_length, timeout);
        if (status != HAL_OK) {
            return status;
        }
    }
    if (rx_length > 0U) {
        return hal_i2c_master_receive(handle, address, rx_data, rx_length, timeout);
    }
    return HAL_OK;
}

/*
 * 带寄存器地址的写。只接受 1/2 字节寄存器宽度；
 * 2 字节时仍按低 8 位建模，因为 PC 内存模型只有 256 个单元。
 */
int hal_i2c_mem_write(hal_i2c_t *handle, uint16_t address,
                                 uint16_t reg, uint8_t reg_size,
                                 const uint8_t *data, size_t length, uint32_t timeout)
{
    size_t i;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (reg_size != 1U && reg_size != 2U) {
        return HAL_INVALID_PARAM;
    }
    if (!pc_i2c_addr_valid(address)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    s_i2c_reg = (uint8_t)(reg & 0xFFU);
    for (i = 0U; i < length; i++) {
        s_i2c_mem[address][s_i2c_reg & 0xFFU] = data[i];
        s_i2c_reg = (uint8_t)((s_i2c_reg + 1U) & 0xFFU);
    }
    return HAL_OK;
}

/* 与 mem_write 对称，按低 8 位寄存器地址连续读。 */
int hal_i2c_mem_read(hal_i2c_t *handle, uint16_t address,
                                uint16_t reg, uint8_t reg_size,
                                uint8_t *data, size_t length, uint32_t timeout)
{
    size_t i;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (reg_size != 1U && reg_size != 2U) {
        return HAL_INVALID_PARAM;
    }
    if (!pc_i2c_addr_valid(address)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    s_i2c_reg = (uint8_t)(reg & 0xFFU);
    for (i = 0U; i < length; i++) {
        data[i] = s_i2c_mem[address][s_i2c_reg & 0xFFU];
        s_i2c_reg = (uint8_t)((s_i2c_reg + 1U) & 0xFFU);
    }
    return HAL_OK;
}

/* DMA 变体直接复用阻塞发送。 */
int hal_i2c_master_transmit_dma(hal_i2c_t *handle, uint16_t address,
                                           const uint8_t *data, size_t length)
{
    return hal_i2c_master_transmit(handle, address, data, length, HAL_TIMEOUT_FOREVER);
}

/* DMA 变体直接复用阻塞接收。 */
int hal_i2c_master_receive_dma(hal_i2c_t *handle, uint16_t address,
                                          uint8_t *data, size_t length)
{
    return hal_i2c_master_receive(handle, address, data, length, HAL_TIMEOUT_FOREVER);
}

/*
 * 用地址范围伪造应答：7 位地址（<=0x7F）视为总线上存在设备，
 * 否则返回 HAL_NOT_FOUND。trials/timeout 均不使用。
 */
int hal_i2c_is_device_ready(hal_i2c_t *handle, uint16_t address,
                                       uint32_t trials, uint32_t timeout)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(trials);
    HAL_UNUSED(timeout);
    return (address <= 0x7FU) ? HAL_OK : HAL_NOT_FOUND;
}

/* 把状态恢复为 READY；PC 不存在总线锁死场景。 */
int hal_i2c_bus_recover(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 中止当前传输，状态回 READY。 */
int hal_i2c_abort(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 句柄为空返回 RESET。 */
hal_state_e hal_i2c_get_state(hal_i2c_t *handle)
{
    if (handle == NULL) {
        return HAL_STATE_RESET;
    }
    return handle->base.state;
}

/* ============================== I2S ============================== */

/* 记录配置与实例标识，置 READY。 */
int hal_i2s_init(hal_i2s_t *handle, const hal_i2s_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    handle->base.instance = (void *)(uintptr_t)(config->id + 1U);
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态。 */
int hal_i2s_deinit(hal_i2s_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 把音频数据写入共享缓冲并记录长度，超过 1KB 的部分静默截断，
 * 模拟发送 FIFO 容量有限；不因截断报错。
 */
int hal_i2s_transmit(hal_i2s_t *handle, const void *data,
                                size_t length, uint32_t timeout)
{
    size_t n;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    n = HAL_MIN(length, PC_I2S_BUF_SIZE);
    if (n > 0U) {
        memcpy(s_i2s_buf, data, n);
    }
    s_i2s_len = n;
    return HAL_OK;
}

/*
 * 回环读出已发送样本；实际可读长度取缓冲中已有长度与请求长度较小者，
 * 不足部分补 0，保证调用方拿到确定数据。
 */
int hal_i2s_receive(hal_i2s_t *handle, void *data,
                               size_t length, uint32_t timeout)
{
    size_t n;

    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    n = HAL_MIN(length, s_i2s_len);
    if (n > 0U) {
        memcpy(data, s_i2s_buf, n);
    }
    if (length > n) {
        memset((uint8_t *)data + n, 0, length - n);
    }
    return HAL_OK;
}

/* DMA 变体复用阻塞发送。 */
int hal_i2s_transmit_dma(hal_i2s_t *handle, const void *data, size_t length)
{
    return hal_i2s_transmit(handle, data, length, HAL_TIMEOUT_FOREVER);
}

/* DMA 变体复用阻塞接收。 */
int hal_i2s_receive_dma(hal_i2s_t *handle, void *data, size_t length)
{
    return hal_i2s_receive(handle, data, length, HAL_TIMEOUT_FOREVER);
}

/* 中止后状态回 READY。 */
int hal_i2s_abort(hal_i2s_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* ============================== CAN ============================== */

/*
 * 按 owner 指针在静态槽位中查找/创建 CAN 上下文。
 * create=false 时只查不建，避免只读 API 意外占用槽位；
 * 槽位耗尽返回 NULL，由调用方转成 HAL_NO_MEMORY 或 HAL_NOT_READY。
 */
static pc_can_ctx_t *pc_can_ctx(hal_can_t *handle, bool create)
{
    int index;

    if (handle == NULL) {
        return NULL;
    }
    for (index = 0; index < PC_CAN_MAX; index++) {
        if (s_can[index].used && s_can[index].owner == handle) {
            return &s_can[index];
        }
    }
    if (!create) {
        return NULL;
    }
    for (index = 0; index < PC_CAN_MAX; index++) {
        if (!s_can[index].used) {
            memset(&s_can[index], 0, sizeof(s_can[index]));
            s_can[index].used = true;
            s_can[index].owner = handle;
            return &s_can[index];
        }
    }
    return NULL;
}

/* 需要先分配到上下文，失败即 HAL_NO_MEMORY，模拟控制器实例耗尽。 */
int hal_can_init(hal_can_t *handle, const hal_can_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (pc_can_ctx(handle, true) == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 释放 owner 对应的槽位（整体清零），再复位句柄。 */
int hal_can_deinit(hal_can_t *handle)
{
    int index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    for (index = 0; index < PC_CAN_MAX; index++) {
        if (s_can[index].used && s_can[index].owner == handle) {
            memset(&s_can[index], 0, sizeof(s_can[index]));
            break;
        }
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 启动只做状态迁移，PC 上没有同步/位定时需要配置。 */
int hal_can_start(hal_can_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 停止后置 RESET，后续收发都会返回 NOT_READY。 */
int hal_can_stop(hal_can_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    return HAL_OK;
}

/*
 * PC 没有总线对端，发送本身不落地；仅在回环/静默回环模式下
 * 触发一次 RX_COMPLETE 回调，模拟控制器自发自收。
 */
int hal_can_transmit(hal_can_t *handle, const hal_can_frame_t *frame,
                                uint32_t timeout)
{
    if (handle == NULL || frame == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    if ((handle->config.mode == HAL_CAN_MODE_LOOPBACK ||
         handle->config.mode == HAL_CAN_MODE_SILENT_LOOPBACK) &&
        handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_RX_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/*
 * 从环形队列取帧：ctx 不存在或队列为空返回 HAL_TIMEOUT（而非错误），
 * 与硬件接收超时语义一致；取出后 head 前进、count 递减。
 */
int hal_can_receive(hal_can_t *handle, hal_can_frame_t *frame,
                               uint32_t timeout)
{
    pc_can_ctx_t *ctx;

    if (handle == NULL || frame == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    ctx = pc_can_ctx(handle, false);
    if (ctx == NULL || ctx->count == 0U) {
        return HAL_TIMEOUT;
    }
    *frame = ctx->queue[ctx->head];
    ctx->head = (ctx->head + 1U) % PC_CAN_QUEUE;
    ctx->count--;
    return HAL_OK;
}

/* 中断方式发送复用阻塞发送（timeout=永久）。 */
int hal_can_transmit_it(hal_can_t *handle, const hal_can_frame_t *frame)
{
    return hal_can_transmit(handle, frame, HAL_TIMEOUT_FOREVER);
}

/*
 * 滤波器仅记录，不做实际报文匹配；
 * 数量达到 PC_CAN_FILTERS 上限返回 HAL_NO_MEMORY。
 */
int hal_can_add_filter(hal_can_t *handle, const hal_can_filter_t *filter)
{
    pc_can_ctx_t *ctx;

    if (handle == NULL || filter == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_can_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    if (ctx->filter_count >= PC_CAN_FILTERS) {
        return HAL_NO_MEMORY;
    }
    ctx->filters[ctx->filter_count] = *filter;
    ctx->filter_count++;
    return HAL_OK;
}

/* 只清滤波器计数、不擦内容（下次 add 会覆盖）；ctx 不存在也返回成功。 */
int hal_can_clear_filters(hal_can_t *handle)
{
    pc_can_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_can_ctx(handle, false);
    if (ctx != NULL) {
        ctx->filter_count = 0U;
    }
    return HAL_OK;
}

/* ============================== ADC ============================== */

/* 保存配置与实例标识，置 READY；采样值来自静态注入数组。 */
int hal_adc_init(hal_adc_t *handle, const hal_adc_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    handle->base.instance = (void *)(uintptr_t)(config->id + 1U);
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态。 */
int hal_adc_deinit(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 仅校验通道号是否超过模拟容量；配置本身不保存，
 * 读取时直接按通道索引取注入值。
 */
int hal_adc_config_channel(hal_adc_t *handle,
                                      const hal_adc_channel_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (config->channel >= PC_ADC_CHANNELS) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 启动只做状态迁移，转换在读取时立即返回。 */
int hal_adc_start(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 停止不改变采样值，状态回 READY。 */
int hal_adc_stop(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 按分辨率计算满量程，并与注入的通道上限取较小值，
 * 保证返回值不超过配置位宽；未设置上限时使用分辨率满量程。
 */
int hal_adc_read(hal_adc_t *handle, uint8_t channel,
                            uint32_t *value, uint32_t timeout)
{
    uint32_t max_value;

    if (handle == NULL || value == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (channel >= PC_ADC_CHANNELS) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    max_value = (uint32_t)((1UL << (uint32_t)handle->config.resolution) - 1UL);
    if (s_adc_max[channel] != 0U && s_adc_max[channel] < max_value) {
        max_value = s_adc_max[channel];
    }
    *value = HAL_MIN(s_adc_value[channel], max_value);
    return HAL_OK;
}

/* 同步触发一次 COMPLETE 回调，模拟转换立即结束。 */
int hal_adc_start_it(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/*
 * 按 buffer 长度循环填充各通道采样值（i % 通道数），
 * 每个元素同样做满量程/注入上限裁剪，最后回调一次 COMPLETE。
 */
int hal_adc_start_dma(hal_adc_t *handle, uint32_t *buffer, size_t length)
{
    uint32_t max_value;
    size_t i;

    if (handle == NULL || (buffer == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    max_value = (uint32_t)((1UL << (uint32_t)handle->config.resolution) - 1UL);
    for (i = 0U; i < length; i++) {
        uint32_t channel = (uint32_t)(i % PC_ADC_CHANNELS);
        uint32_t limit = max_value;
        if (s_adc_max[channel] != 0U && s_adc_max[channel] < limit) {
            limit = s_adc_max[channel];
        }
        buffer[i] = HAL_MIN(s_adc_value[channel], limit);
    }
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/* PC 无校准流程，仅校验句柄与状态。 */
int hal_adc_calibrate(hal_adc_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    return HAL_OK;
}

/* 分辨率非法（0 或 >32）返回 0，避免 1UL<<32 的未定义行为。 */
uint32_t hal_adc_get_max_value(hal_adc_t *handle)
{
    uint32_t width;

    if (handle == NULL) {
        return 0U;
    }
    width = (uint32_t)handle->config.resolution;
    if (width == 0U || width > 32U) {
        return 0U;
    }
    return (uint32_t)((1UL << width) - 1UL);
}

/* ============================== DAC ============================== */

/* 保存配置，置 READY。 */
int hal_dac_init(hal_dac_t *handle, const hal_dac_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态。 */
int hal_dac_deinit(hal_dac_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 启动只做状态迁移。 */
int hal_dac_start(hal_dac_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 停止输出，状态回 READY。 */
int hal_dac_stop(hal_dac_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 通道号越界回退到 0，值裁剪到 12 位满量程 4095，
 * 模拟 DAC 的饱和输出行为。
 */
int hal_dac_write(hal_dac_t *handle, uint32_t value)
{
    uint8_t channel;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    channel = handle->config.channel;
    if (channel >= PC_DAC_CHANNELS) {
        channel = 0U;
    }
    s_dac_value[channel] = (value > 4095U) ? 4095U : value;
    return HAL_OK;
}

/* 逐点写入；任一失败立即返回，边界处理与单点写入一致。 */
int hal_dac_write_dma(hal_dac_t *handle, const uint32_t *buffer, size_t length)
{
    size_t i;

    if (handle == NULL || (buffer == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    for (i = 0U; i < length; i++) {
        int status = hal_dac_write(handle, buffer[i]);
        if (status != HAL_OK) {
            return status;
        }
    }
    return HAL_OK;
}

/* ============================== OPAMP ============================== */

/* 放大器无真实模拟通路，只保存配置/状态，供上层流程跑通。 */
int hal_opamp_init(hal_opamp_t *handle, const hal_opamp_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 启动仅做状态迁移。 */
int hal_opamp_start(hal_opamp_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 停止仅做状态迁移。 */
int hal_opamp_stop(hal_opamp_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* ============================== TIM ============================== */

/*
 * 按 owner 查找/创建定时器上下文。
 * 创建时计数器清零且标记为未启动，避免沿用槽位里的脏状态。
 */
static pc_tim_ctx_t *pc_tim_ctx(hal_tim_t *handle, bool create)
{
    int index;

    if (handle == NULL) {
        return NULL;
    }
    for (index = 0; index < PC_TIM_MAX; index++) {
        if (s_tim[index].used && s_tim[index].owner == handle) {
            return &s_tim[index];
        }
    }
    if (!create) {
        return NULL;
    }
    for (index = 0; index < PC_TIM_MAX; index++) {
        if (!s_tim[index].used) {
            s_tim[index].used = true;
            s_tim[index].owner = handle;
            s_tim[index].counter = 0U;
            s_tim[index].started = false;
            return &s_tim[index];
        }
    }
    return NULL;
}

/* 上下文分配失败返回 HAL_NO_MEMORY。 */
int hal_tim_init(hal_tim_t *handle, const hal_tim_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (pc_tim_ctx(handle, true) == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 释放 owner 对应槽位并复位句柄。 */
int hal_tim_deinit(hal_tim_t *handle)
{
    int index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    for (index = 0; index < PC_TIM_MAX; index++) {
        if (s_tim[index].used && s_tim[index].owner == handle) {
            memset(&s_tim[index], 0, sizeof(s_tim[index]));
            break;
        }
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 启动后置 BUSY。PC 无真实计数推进，
 * counter 只由 set_counter 或测试注入改变。
 */
int hal_tim_start(hal_tim_t *handle)
{
    pc_tim_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_tim_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->started = true;
    handle->base.state = HAL_STATE_BUSY;
    return HAL_OK;
}

/* 停止但保留 counter，状态回 READY。 */
int hal_tim_stop(hal_tim_t *handle)
{
    pc_tim_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_tim_ctx(handle, false);
    if (ctx != NULL) {
        ctx->started = false;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 启动并立即回调一次 COMPLETE，模拟一次更新事件。 */
int hal_tim_start_it(hal_tim_t *handle)
{
    pc_tim_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_tim_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->started = true;
    handle->base.state = HAL_STATE_BUSY;
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/* 中断方式停止等同普通停止。 */
int hal_tim_stop_it(hal_tim_t *handle)
{
    return hal_tim_stop(handle);
}

/* 只改配置周期，不重算计数；近似“下次更新生效”语义。 */
int hal_tim_set_period(hal_tim_t *handle, uint32_t period)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config.period = period;
    return HAL_OK;
}

/* 只改预分频配置，不做真实时钟分频。 */
int hal_tim_set_prescaler(hal_tim_t *handle, uint32_t prescaler)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config.prescaler = prescaler;
    return HAL_OK;
}

/* 写计数器需要已分配的上下文，否则返回 NOT_READY。 */
int hal_tim_set_counter(hal_tim_t *handle, uint32_t counter)
{
    pc_tim_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_tim_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->counter = counter;
    return HAL_OK;
}

/* 句柄或上下文不存在返回 0，便于上层无分支调用。 */
uint32_t hal_tim_get_counter(hal_tim_t *handle)
{
    pc_tim_ctx_t *ctx;

    if (handle == NULL) {
        return 0U;
    }
    ctx = pc_tim_ctx(handle, false);
    return (ctx != NULL) ? ctx->counter : 0U;
}

/* ============================== PWM ============================== */

/* 占空比以万分之一为单位，>10000 视为非法；PC 不输出真实波形。 */
int hal_pwm_init(hal_pwm_t *handle, const hal_pwm_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->duty > 10000U) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->base.instance = (void *)(uintptr_t)(config->id + 1U);
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态。 */
int hal_pwm_deinit(hal_pwm_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 启动只做状态迁移，不产生波形。 */
int hal_pwm_start(hal_pwm_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 停止输出，状态回 READY。 */
int hal_pwm_stop(hal_pwm_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 频率 0 非法（无意义且会给上层带来除零风险），其余仅记录。 */
int hal_pwm_set_frequency(hal_pwm_t *handle, uint32_t frequency)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (frequency == 0U) {
        return HAL_INVALID_PARAM;
    }
    handle->config.frequency = frequency;
    return HAL_OK;
}

/* 与初始化一致，做 0..10000 范围校验。 */
int hal_pwm_set_duty(hal_pwm_t *handle, uint32_t duty)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (duty > 10000U) {
        return HAL_INVALID_PARAM;
    }
    handle->config.duty = duty;
    return HAL_OK;
}

/* 极性仅保存，不反转实际输出。 */
int hal_pwm_set_polarity(hal_pwm_t *handle, hal_pwm_polarity_e polarity)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config.polarity = polarity;
    return HAL_OK;
}

/* ============================== CAPTURE ============================== */

/* 按 owner 查找/创建捕获上下文，创建时捕获值清零。 */
static pc_capture_ctx_t *pc_capture_ctx(hal_capture_t *handle, bool create)
{
    int index;

    if (handle == NULL) {
        return NULL;
    }
    for (index = 0; index < PC_CAPTURE_MAX; index++) {
        if (s_capture[index].used && s_capture[index].owner == handle) {
            return &s_capture[index];
        }
    }
    if (!create) {
        return NULL;
    }
    for (index = 0; index < PC_CAPTURE_MAX; index++) {
        if (!s_capture[index].used) {
            s_capture[index].used = true;
            s_capture[index].owner = handle;
            s_capture[index].value = 0U;
            return &s_capture[index];
        }
    }
    return NULL;
}

/* 上下文分配失败返回 HAL_NO_MEMORY。 */
int hal_capture_init(hal_capture_t *handle,
                                const hal_capture_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (pc_capture_ctx(handle, true) == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/*
 * 置 BUSY 表示等待边沿。PC 不会自动捕获，
 * 捕获值需通过 ros_pc_capture_set 注入。
 */
int hal_capture_start(hal_capture_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_BUSY;
    return HAL_OK;
}

/* 停止等待，状态回 READY。 */
int hal_capture_stop(hal_capture_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/* 上下文不存在返回 NOT_READY；启动后立即回调一次，模拟捕获完成中断。 */
int hal_capture_start_it(hal_capture_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (pc_capture_ctx(handle, false) == NULL) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_BUSY;
    if (handle->callback != NULL) {
        handle->callback(handle, HAL_EVENT_COMPLETE, handle->user_data);
    }
    return HAL_OK;
}

/* 无上下文返回 0，避免上层解引用失败。 */
uint32_t hal_capture_get_value(hal_capture_t *handle)
{
    pc_capture_ctx_t *ctx;

    if (handle == NULL) {
        return 0U;
    }
    ctx = pc_capture_ctx(handle, false);
    return (ctx != NULL) ? ctx->value : 0U;
}

/* ============================== ENCODER ============================== */

/* 按 owner 查找/创建编码器上下文，创建时计数清零。 */
static pc_encoder_ctx_t *pc_encoder_ctx(hal_encoder_t *handle, bool create)
{
    int index;

    if (handle == NULL) {
        return NULL;
    }
    for (index = 0; index < PC_ENCODER_MAX; index++) {
        if (s_encoder[index].used && s_encoder[index].owner == handle) {
            return &s_encoder[index];
        }
    }
    if (!create) {
        return NULL;
    }
    for (index = 0; index < PC_ENCODER_MAX; index++) {
        if (!s_encoder[index].used) {
            s_encoder[index].used = true;
            s_encoder[index].owner = handle;
            s_encoder[index].count = 0;
            return &s_encoder[index];
        }
    }
    return NULL;
}

/* 上下文分配失败返回 HAL_NO_MEMORY。 */
int hal_encoder_init(hal_encoder_t *handle,
                                const hal_encoder_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (pc_encoder_ctx(handle, true) == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 置 BUSY 表示开始计数；PC 不会自动累加，计数由测试注入。 */
int hal_encoder_start(hal_encoder_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_BUSY;
    return HAL_OK;
}

/* 停止计数，状态回 READY。 */
int hal_encoder_stop(hal_encoder_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 读取计数时按 config.reverse 取反，模拟正交解码方向；
 * 句柄或上下文不存在返回 0。
 */
int32_t hal_encoder_get_count(hal_encoder_t *handle)
{
    pc_encoder_ctx_t *ctx;

    if (handle == NULL) {
        return 0;
    }
    ctx = pc_encoder_ctx(handle, false);
    if (ctx == NULL) {
        return 0;
    }
    return handle->config.reverse ? -ctx->count : ctx->count;
}

/* 写计数需已初始化上下文，否则返回 NOT_READY。 */
int hal_encoder_set_count(hal_encoder_t *handle, int32_t count)
{
    pc_encoder_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_encoder_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->count = count;
    return HAL_OK;
}

/* ============================== WDG ============================== */

/* 保存配置并置 READY；PC 不会真的启动喂狗计时。 */
int hal_wdg_init(hal_wdg_t *handle, const hal_wdg_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 启动仅做状态迁移。 */
int hal_wdg_start(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    handle->base.state = HAL_STATE_READY;
    return HAL_OK;
}

/*
 * 仅累加刷新计数供测试断言，PC 不会真的复位；
 * 复位标志 s_wdg_reset_flag 由测试自行设置。
 */
int hal_wdg_refresh(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    s_wdg_refresh_count++;
    return HAL_OK;
}

/* 停止后置 RESET，后续 refresh 会返回 NOT_READY。 */
int hal_wdg_stop(hal_wdg_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    return HAL_OK;
}

/* 查询“看门狗溢出导致复位”的模拟标志。 */
bool hal_wdg_is_reset(void)
{
    return s_wdg_reset_flag;
}

/* 清除复位标志，模拟上电后读取并清状态。 */
void hal_wdg_clear_reset_flag(void)
{
    s_wdg_reset_flag = false;
}

/* ============================== RTC ============================== */

/*
 * 标准闰年规则：能被 4 整除且不能被 100 整除，或能被 400 整除。
 * 仅用于时间戳换算的天数累计。
 */
static bool pc_rtc_leap(uint32_t year)
{
    return ((year % 4U) == 0U && (year % 100U) != 0U) || ((year % 400U) == 0U);
}

/*
 * 只做粗粒度校验（月 1..12、日 1..31），不检查每月实际天数，
 * 模拟 RTC 硬件不拒绝“2 月 31 日”这类值的宽松行为。
 */
static bool pc_rtc_valid(const hal_rtc_time_t *time)
{
    return time->month >= 1U && time->month <= 12U &&
           time->day >= 1U && time->day <= 31U &&
           time->hour < 24U && time->minute < 60U && time->second < 60U;
}

/* 逐字段比较，供闹钟匹配使用。 */
static bool pc_rtc_equal(const hal_rtc_time_t *a, const hal_rtc_time_t *b)
{
    return a->year == b->year && a->month == b->month && a->day == b->day &&
           a->hour == b->hour && a->minute == b->minute && a->second == b->second;
}

/*
 * 把 RTC 时间换算成自 1970 起的 Unix 时间戳。
 * 年份早于 1970 返回 0；月/日越界先钳位，避免查表越界或出现负时间；
 * 天数用 int64 累加，防止大年份下 32 位溢出。
 */
static uint32_t pc_rtc_timestamp(const hal_rtc_time_t *time)
{
    static const uint16_t days_before_month[12] = {
        0U, 31U, 59U, 90U, 120U, 151U, 181U, 212U, 243U, 273U, 304U, 334U
    };
    int32_t year = (int32_t)time->year;
    uint32_t month = time->month;
    uint32_t day = time->day;
    int64_t days = 0;
    int32_t y;

    if (year < 1970) {
        return 0U;
    }
    if (month < 1U) {
        month = 1U;
    } else if (month > 12U) {
        month = 12U;
    }
    if (day < 1U) {
        day = 1U;
    } else if (day > 31U) {
        day = 31U;
    }
    for (y = 1970; y < year; y++) {
        days += pc_rtc_leap((uint32_t)y) ? 366 : 365;
    }
    days += days_before_month[month - 1U];
    if (month > 2U && pc_rtc_leap((uint32_t)year)) {
        days += 1;
    }
    days += (int64_t)(day - 1U);
    return (uint32_t)(days * 86400 +
                      (int64_t)time->hour * 3600 +
                      (int64_t)time->minute * 60 +
                      (int64_t)time->second);
}

/* PC 无需配置备份域/时钟源，空实现。 */
int hal_rtc_init(void)
{
    return HAL_OK;
}

/* 反初始化保留当前时间，模拟掉电后 RTC 域仍由电池维持。 */
int hal_rtc_deinit(void)
{
    return HAL_OK;
}

/* 合法才写入；非法时间不覆盖原值，避免把状态改坏。 */
int hal_rtc_set_time(const hal_rtc_time_t *time)
{
    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (!pc_rtc_valid(time)) {
        return HAL_INVALID_PARAM;
    }
    s_rtc_time = *time;
    return HAL_OK;
}

/*
 * 读取当前时间时顺带检查闹钟：若某个闹钟已使能、尚未触发，
 * 且与当前时间相等，则置 fired 后回调，模拟“读取时处理闹钟中断”。
 */
int hal_rtc_get_time(hal_rtc_time_t *time)
{
    uint32_t i;

    if (time == NULL) {
        return HAL_INVALID_PARAM;
    }
    *time = s_rtc_time;
    for (i = 0U; i < HAL_ARRAY_SIZE(s_rtc_alarm); i++) {
        pc_rtc_alarm_t *alarm = &s_rtc_alarm[i];
        if (alarm->enabled && !alarm->fired && pc_rtc_equal(&alarm->time, &s_rtc_time)) {
            alarm->fired = true;
            if (alarm->callback != NULL) {
                alarm->callback((hal_rtc_alarm_e)i, alarm->user_data);
            }
        }
    }
    return HAL_OK;
}

/*
 * 写入闹钟并清除 fired，使同一次设置只会触发一次；
 * 闹钟索引越界返回 HAL_INVALID_PARAM。
 */
int hal_rtc_set_alarm(hal_rtc_alarm_e alarm, const hal_rtc_alarm_config_t *config)
{
    pc_rtc_alarm_t *ctx;

    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if ((uint32_t)alarm >= HAL_ARRAY_SIZE(s_rtc_alarm)) {
        return HAL_INVALID_PARAM;
    }
    ctx = &s_rtc_alarm[alarm];
    ctx->enabled = true;
    ctx->fired = false;
    ctx->time = config->time;
    ctx->callback = config->callback;
    ctx->user_data = config->user_data;
    return HAL_OK;
}

/* 只清使能位，保留时间与回调，便于再次开启。 */
int hal_rtc_disable_alarm(hal_rtc_alarm_e alarm)
{
    if ((uint32_t)alarm >= HAL_ARRAY_SIZE(s_rtc_alarm)) {
        return HAL_INVALID_PARAM;
    }
    s_rtc_alarm[alarm].enabled = false;
    return HAL_OK;
}

/* 基于当前 RTC 时间换算 Unix 时间戳。 */
int hal_rtc_get_timestamp(uint32_t *timestamp)
{
    if (timestamp == NULL) {
        return HAL_INVALID_PARAM;
    }
    *timestamp = pc_rtc_timestamp(&s_rtc_time);
    return HAL_OK;
}

/* ============================== FLASH ============================== */

/* 首次访问时把介质填成 0xFF（擦除态），避免未初始化内存被当成已编程数据。 */
static void pc_flash_ensure(void)
{
    if (!s_flash_ready) {
        memset(s_flash, 0xFF, sizeof(s_flash));
        s_flash_ready = true;
    }
}

/*
 * 填充 info 描述（起始 0、64KB、擦除粒度 1KB、按字节编程），
 * 并置 READY；介质内容按需惰性初始化。
 */
int hal_flash_init(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_flash_ensure();
    handle->info.start = 0U;
    handle->info.size = PC_FLASH_SIZE;
    handle->info.erase_size = PC_FLASH_ERASE;
    handle->info.program_size = 1U;
    handle->info.flags = HAL_FLASH_FLAG_READ | HAL_FLASH_FLAG_WRITE | HAL_FLASH_FLAG_ERASE;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态，介质内容不擦除，模拟 Flash 掉电保持。 */
int hal_flash_deinit(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 复制 info 副本，防止调用方修改内部状态；RESET 态返回 NOT_READY。 */
int hal_flash_get_info(hal_flash_t *handle, hal_flash_info_t *info)
{
    if (handle == NULL || info == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    *info = handle->info;
    return HAL_OK;
}

/*
 * [address, address+length) 必须落在 Flash 容量内：
 * 先判 address 上界，再比较剩余长度，避免 address+length 溢出。
 */
int hal_flash_read(hal_flash_t *handle, uintptr_t address,
                              void *buffer, size_t length)
{
    if (handle == NULL || (buffer == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (address > (uintptr_t)PC_FLASH_SIZE ||
        length > (size_t)((uintptr_t)PC_FLASH_SIZE - address)) {
        return HAL_INVALID_PARAM;
    }
    pc_flash_ensure();
    if (length > 0U) {
        memcpy(buffer, &s_flash[address], length);
    }
    return HAL_OK;
}

/*
 * 写不做“只能 1→0”的位约束，直接覆盖，模拟简化介质；
 * 范围检查同 read。
 */
int hal_flash_write(hal_flash_t *handle, uintptr_t address,
                               const void *buffer, size_t length)
{
    if (handle == NULL || (buffer == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (address > (uintptr_t)PC_FLASH_SIZE ||
        length > (size_t)((uintptr_t)PC_FLASH_SIZE - address)) {
        return HAL_INVALID_PARAM;
    }
    pc_flash_ensure();
    if (length > 0U) {
        memcpy(&s_flash[address], buffer, length);
    }
    return HAL_OK;
}

/* 擦除为 0xFF；不要求地址按页对齐，方便测试只擦一小段。 */
int hal_flash_erase(hal_flash_t *handle, uintptr_t address, size_t length)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (address > (uintptr_t)PC_FLASH_SIZE ||
        length > (size_t)((uintptr_t)PC_FLASH_SIZE - address)) {
        return HAL_INVALID_PARAM;
    }
    pc_flash_ensure();
    if (length > 0U) {
        memset(&s_flash[address], 0xFF, length);
    }
    return HAL_OK;
}

/* 无写保护硬件，仅做参数校验的空实现。 */
int hal_flash_lock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* 解除写保护为空实现。 */
int hal_flash_unlock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return HAL_OK;
}

/* ============================== CRC ============================== */

/* 按 owner 查找/创建 CRC 上下文，创建时状态置 0。 */
static pc_crc_ctx_t *pc_crc_ctx(hal_crc_t *handle, bool create)
{
    int index;

    if (handle == NULL) {
        return NULL;
    }
    for (index = 0; index < PC_CRC_MAX; index++) {
        if (s_crc[index].used && s_crc[index].owner == handle) {
            return &s_crc[index];
        }
    }
    if (!create) {
        return NULL;
    }
    for (index = 0; index < PC_CRC_MAX; index++) {
        if (!s_crc[index].used) {
            s_crc[index].used = true;
            s_crc[index].owner = handle;
            s_crc[index].state = 0U;
            return &s_crc[index];
        }
    }
    return NULL;
}

/* 按给定位宽翻转比特序，供 input_reverse/output_reverse 使用。 */
static uint32_t pc_crc_reverse_bits(uint32_t value, uint32_t width)
{
    uint32_t result = 0U;
    uint32_t i;

    for (i = 0U; i < width; i++) {
        result = (result << 1) | (value & 1U);
        value >>= 1;
    }
    return result;
}

/*
 * 逐位 CRC 计算：
 * - 宽度 32 时用 0xFFFFFFFF 掩码，避免 1UL<<32 的未定义行为；
 * - 每字节先按 input_reverse 翻位，再对齐到高位做 8 次移位；
 * - 初始值先掩码，最后按需 output_reverse 并异或 xor_output。
 */
static uint32_t pc_crc_compute(const hal_crc_config_t *config,
                                const uint8_t *data, size_t length)
{
    uint32_t width = (uint32_t)config->width;
    uint32_t mask = (width >= 32U) ? 0xFFFFFFFFU : ((1UL << width) - 1UL);
    uint32_t top = (width >= 32U) ? 0x80000000U : (uint32_t)(1UL << (width - 1U));
    uint32_t crc = config->initial_value & mask;
    size_t i;

    for (i = 0U; i < length; i++) {
        uint32_t byte = data[i];
        uint32_t bit;

        if (config->input_reverse) {
            byte = pc_crc_reverse_bits(byte, 8U);
        }
        crc ^= (byte << (width - 8U)) & mask;
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & top) != 0U) {
                crc = ((crc << 1) ^ config->polynomial) & mask;
            } else {
                crc = (crc << 1) & mask;
            }
        }
    }
    if (config->output_reverse) {
        crc = pc_crc_reverse_bits(crc, width);
    }
    return (crc ^ config->xor_output) & mask;
}

/* 只接受 8/16/32 位宽，并把上下文状态初始化为配置的初始值。 */
int hal_crc_init(hal_crc_t *handle, const hal_crc_config_t *config)
{
    pc_crc_ctx_t *ctx;

    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (config->width != HAL_CRC_WIDTH_8 &&
        config->width != HAL_CRC_WIDTH_16 &&
        config->width != HAL_CRC_WIDTH_32) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_crc_ctx(handle, true);
    if (ctx == NULL) {
        return HAL_NO_MEMORY;
    }
    handle->config = *config;
    ctx->state = config->initial_value;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 状态回到配置的初始值；无上下文返回 NOT_READY。 */
int hal_crc_reset(hal_crc_t *handle)
{
    pc_crc_ctx_t *ctx;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    ctx = pc_crc_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->state = handle->config.initial_value;
    return HAL_OK;
}

/* 一次性计算并写回上下文状态，result 同时返回，便于连续调用场景。 */
int hal_crc_calculate(hal_crc_t *handle, const void *data,
                                 size_t length, uint32_t *result)
{
    pc_crc_ctx_t *ctx;

    if (handle == NULL || result == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    ctx = pc_crc_ctx(handle, false);
    if (ctx == NULL) {
        return HAL_NOT_READY;
    }
    ctx->state = pc_crc_compute(&handle->config, (const uint8_t *)data, length);
    *result = ctx->state;
    return HAL_OK;
}

/* 释放 owner 槽位并复位句柄。 */
int hal_crc_deinit(hal_crc_t *handle)
{
    int index;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    for (index = 0; index < PC_CRC_MAX; index++) {
        if (s_crc[index].used && s_crc[index].owner == handle) {
            memset(&s_crc[index], 0, sizeof(s_crc[index]));
            break;
        }
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* ============================== RNG ============================== */

/* 线性同余发生器，无需真实熵源，保证同一环境下序列可复现。 */
static uint32_t pc_rng_next(void)
{
    s_rng_state = s_rng_state * 1664525U + 1013904223U;
    return s_rng_state;
}

/* 重置种子，保证每次 init 后随机序列一致，便于测试断言。 */
int hal_rng_init(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_rng_state = PC_RNG_SEED;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态，不重置种子（下一次 init 才重置）。 */
int hal_rng_deinit(hal_rng_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 取下一个 32 位随机数；RESET 态返回 NOT_READY。 */
int hal_rng_get(hal_rng_t *handle, uint32_t *value)
{
    if (handle == NULL || value == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    *value = pc_rng_next();
    return HAL_OK;
}

/* 按 4 字节一组填充；尾部不足 4 字节时截断写入，避免越界。 */
int hal_rng_generate(hal_rng_t *handle, void *buffer, size_t length)
{
    uint8_t *out = (uint8_t *)buffer;
    size_t i;

    if (handle == NULL || (buffer == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    for (i = 0U; i < length; i++) {
        if ((i % 4U) == 0U) {
            uint32_t value = pc_rng_next();
            size_t j;
            for (j = 0U; j < 4U && (i + j) < length; j++) {
                out[i + j] = (uint8_t)(value >> (8U * j));
            }
        }
    }
    return HAL_OK;
}

/* ============================== PWR ============================== */

/* 无低功耗硬件，空实现。 */
int hal_pwr_init(void)
{
    return HAL_OK;
}

/*
 * 只把唤醒源记录进状态，不真正进入低功耗；
 * low_power_regulator 字段不使用。
 */
int hal_pwr_enter(const hal_pwr_config_t *config)
{
    if (config == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_pwr_status.wakeup_flags = config->wakeup_sources;
    HAL_UNUSED(config->low_power_regulator);
    return HAL_OK;
}

/* 返回当前状态副本，供上层查询唤醒/复位标志。 */
int hal_pwr_get_status(hal_pwr_status_t *status)
{
    if (status == NULL) {
        return HAL_INVALID_PARAM;
    }
    *status = s_pwr_status;
    return HAL_OK;
}

/* 清复位与唤醒标志，模拟读后清除的硬件行为。 */
int hal_pwr_clear_flags(void)
{
    s_pwr_status.reset_flags = 0U;
    s_pwr_status.wakeup_flags = 0U;
    return HAL_OK;
}

/* ============================== QSPI ============================== */

/* 保存配置并置 READY。 */
int hal_qspi_init(hal_qspi_t *handle, const hal_qspi_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态；不改变内存映射标志。 */
int hal_qspi_deinit(hal_qspi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 命令仅校验参数/状态后返回成功，不模拟 Flash 时序与数据。 */
int hal_qspi_command(hal_qspi_t *handle, const hal_qspi_command_t *command)
{
    if (handle == NULL || command == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    return HAL_OK;
}

/* 发送数据被丢弃，仅校验参数。 */
int hal_qspi_transmit(hal_qspi_t *handle, const void *data,
                                 size_t length, uint32_t timeout)
{
    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    return HAL_OK;
}

/* 清零接收缓冲，模拟外部存储无有效内容。 */
int hal_qspi_receive(hal_qspi_t *handle, void *data,
                                size_t length, uint32_t timeout)
{
    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(timeout);
    if (length > 0U) {
        memset(data, 0, length);
    }
    return HAL_OK;
}

/* 用标志位表达映射态，不建立真实地址映射。 */
int hal_qspi_memory_map(hal_qspi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    s_qspi_mapped = true;
    return HAL_OK;
}

/* 清除映射标志。 */
int hal_qspi_memory_unmap(hal_qspi_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_qspi_mapped = false;
    return HAL_OK;
}

/* ============================== SDIO ============================== */

/*
 * 先判起始块不越界，再用剩余块数比较，
 * 避免 block + block_count 相加溢出。
 */
static bool pc_sdio_range_valid(uint32_t block, size_t block_count)
{
    if (block > PC_SDIO_BLOCKS) {
        return false;
    }
    return block_count <= (size_t)(PC_SDIO_BLOCKS - block);
}

/* 保存配置并置 READY。 */
int hal_sdio_init(hal_sdio_t *handle, const hal_sdio_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 复位句柄状态，卡内容保持不变。 */
int hal_sdio_deinit(hal_sdio_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/*
 * 按块号换算字节偏移后整块拷贝；
 * 范围非法返回参数错误，block_count=0 时允许空读。
 */
int hal_sdio_read(hal_sdio_t *handle, uint32_t block, void *buffer,
                             size_t block_count, uint32_t timeout)
{
    size_t offset;

    if (handle == NULL || (buffer == NULL && block_count > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (!pc_sdio_range_valid(block, block_count)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    offset = (size_t)block * PC_SDIO_BLOCK_SIZE;
    if (block_count > 0U) {
        memcpy(buffer, &s_sdio[offset], block_count * PC_SDIO_BLOCK_SIZE);
    }
    return HAL_OK;
}

/* 与读对称；不做写保护与对齐校验。 */
int hal_sdio_write(hal_sdio_t *handle, uint32_t block,
                              const void *buffer, size_t block_count, uint32_t timeout)
{
    size_t offset;

    if (handle == NULL || (buffer == NULL && block_count > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (!pc_sdio_range_valid(block, block_count)) {
        return HAL_INVALID_PARAM;
    }
    HAL_UNUSED(timeout);
    offset = (size_t)block * PC_SDIO_BLOCK_SIZE;
    if (block_count > 0U) {
        memcpy(&s_sdio[offset], buffer, block_count * PC_SDIO_BLOCK_SIZE);
    }
    return HAL_OK;
}

/* DMA 读复用阻塞读（timeout=永久）。 */
int hal_sdio_read_dma(hal_sdio_t *handle, uint32_t block,
                                 void *buffer, size_t block_count)
{
    return hal_sdio_read(handle, block, buffer, block_count, HAL_TIMEOUT_FOREVER);
}

/* DMA 写复用阻塞写。 */
int hal_sdio_write_dma(hal_sdio_t *handle, uint32_t block,
                                  const void *buffer, size_t block_count)
{
    return hal_sdio_write(handle, block, buffer, block_count, HAL_TIMEOUT_FOREVER);
}

/* ============================== USB ============================== */

/* 初始化时清掉启动/连接标志，避免上一实例状态残留。 */
int hal_usb_init(hal_usb_t *handle, const hal_usb_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    s_usb_started = false;
    s_usb_connected = false;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 反初始化同样清除启动/连接标志并复位句柄。 */
int hal_usb_deinit(hal_usb_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_usb_started = false;
    s_usb_connected = false;
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 置启动标志；不模拟枚举握手过程。 */
int hal_usb_start(hal_usb_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    s_usb_started = true;
    return HAL_OK;
}

/* 停止并断开连接。 */
int hal_usb_stop(hal_usb_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_usb_started = false;
    s_usb_connected = false;
    return HAL_OK;
}

/* 仅维护连接标志供上层查询；需非 RESET 态。 */
int hal_usb_connect(hal_usb_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    s_usb_connected = true;
    return HAL_OK;
}

/* 清除连接标志，不校验当前状态。 */
int hal_usb_disconnect(hal_usb_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_usb_connected = false;
    return HAL_OK;
}

/* ============================== ETH ============================== */

/* 保存配置并重置发送长度与启动标志。 */
int hal_eth_init(hal_eth_t *handle, const hal_eth_config_t *config)
{
    if (handle == NULL || config == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->config = *config;
    handle->callback = NULL;
    handle->user_data = NULL;
    s_eth_started = false;
    s_eth_len = 0U;
    pc_handle_ready(&handle->base, HAL_STATE_READY);
    return HAL_OK;
}

/* 停止并清空发送长度，帧缓冲内容不擦除。 */
int hal_eth_deinit(hal_eth_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_eth_started = false;
    s_eth_len = 0U;
    pc_handle_deinit(&handle->base);
    return HAL_OK;
}

/* 置启动标志；发送前会检查该标志。 */
int hal_eth_start(hal_eth_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    s_eth_started = true;
    return HAL_OK;
}

/* 停止后不再允许发送。 */
int hal_eth_stop(hal_eth_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    s_eth_started = false;
    return HAL_OK;
}

/*
 * 需要已启动，否则返回 NOT_READY；超过 2048 字节截断，
 * 模拟单帧缓冲上限。
 */
int hal_eth_transmit(hal_eth_t *handle, const void *data, size_t length)
{
    if (handle == NULL || (data == NULL && length > 0U)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET || !s_eth_started) {
        return HAL_NOT_READY;
    }
    s_eth_len = HAL_MIN(length, PC_ETH_FRAME_MAX);
    if (s_eth_len > 0U) {
        memcpy(s_eth_frame, data, s_eth_len);
    }
    return HAL_OK;
}

/* PC 无对端回包，恒返回 0 长度（成功）；buffer_size 不使用。 */
int hal_eth_receive(hal_eth_t *handle, void *buffer,
                               size_t buffer_size, size_t *received_length)
{
    if (handle == NULL || buffer == NULL || received_length == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    HAL_UNUSED(buffer_size);
    *received_length = 0U;
    return HAL_OK;
}

/* ============================== 测试辅助 ============================== */

/*
 * 一次性把所有静态外设状态恢复初始值（Flash 为 0xFF），
 * 保证测试用例之间互相隔离；同时重置 OS/UART 子模块状态。
 */
void ros_pc_reset_state(void)
{
    ros_pc_os_reset_state();

    memset(s_clock_freq, 0, sizeof(s_clock_freq));
    memset(s_gpio, 0, sizeof(s_gpio));
    memset(s_exti, 0, sizeof(s_exti));

    pc_uart_reset();
    memset(s_i2c_mem, 0, sizeof(s_i2c_mem));
    s_i2c_reg = 0U;

    memset(s_i2s_buf, 0, sizeof(s_i2s_buf));
    s_i2s_len = 0U;

    memset(s_can, 0, sizeof(s_can));

    memset(s_adc_value, 0, sizeof(s_adc_value));
    memset(s_adc_max, 0, sizeof(s_adc_max));
    memset(s_dac_value, 0, sizeof(s_dac_value));

    memset(s_tim, 0, sizeof(s_tim));
    memset(s_capture, 0, sizeof(s_capture));
    memset(s_encoder, 0, sizeof(s_encoder));

    s_wdg_refresh_count = 0U;
    s_wdg_reset_flag = false;

    memset(&s_rtc_time, 0, sizeof(s_rtc_time));
    memset(s_rtc_alarm, 0, sizeof(s_rtc_alarm));

    memset(s_flash, 0xFF, sizeof(s_flash));
    s_flash_ready = true;

    memset(s_crc, 0, sizeof(s_crc));

    s_rng_state = PC_RNG_SEED;

    memset(&s_pwr_status, 0, sizeof(s_pwr_status));

    s_qspi_mapped = false;

    memset(s_sdio, 0, sizeof(s_sdio));

    s_usb_started = false;
    s_usb_connected = false;

    s_eth_started = false;
    s_eth_len = 0U;
    memset(s_eth_frame, 0, sizeof(s_eth_frame));

}


/* 注入 ADC 采样值；通道越界静默忽略，防止越界写静态数组。 */
void ros_pc_adc_set(uint8_t channel, uint32_t value)
{
    if (channel < PC_ADC_CHANNELS) {
        s_adc_value[channel] = value;
    }
}

/* 注入通道量程上限，模拟输出范围受限的传感器。 */
void ros_pc_adc_set_max(uint8_t channel, uint32_t max)
{
    if (channel < PC_ADC_CHANNELS) {
        s_adc_max[channel] = max;
    }
}

/*
 * 手动触发 EXTI 回调，模拟外部边沿。
 * 只有已初始化且处于使能态才回调，引脚编码非法直接返回。
 */
void ros_pc_exti_trigger(uint16_t pin)
{
    pc_exti_t *exti;

    if (!pc_gpio_valid(pin)) {
        return;
    }
    exti = &s_exti[HAL_PIN_GET_PORT(pin)][HAL_PIN_GET_INDEX(pin)];
    if (exti->initialized && exti->enabled && exti->config.callback != NULL) {
        exti->config.callback(pin, exti->config.user_data);
    }
}

/*
 * 向 CAN 接收队列注入一帧：队满时丢弃最旧帧（head 前移）再在尾插入，
 * 随后触发 RX_COMPLETE。create=true 允许为尚未 init 的句柄建上下文，
 * 便于“先注入数据、后初始化”的测试写法。
 */
void ros_pc_can_inject(hal_can_t *h, const hal_can_frame_t *frame)
{
    pc_can_ctx_t *ctx;
    uint32_t tail;

    if (h == NULL || frame == NULL) {
        return;
    }
    ctx = pc_can_ctx(h, true);
    if (ctx == NULL) {
        return;
    }
    if (ctx->count >= PC_CAN_QUEUE) {
        ctx->head = (ctx->head + 1U) % PC_CAN_QUEUE;
        ctx->count--;
    }
    tail = (ctx->head + ctx->count) % PC_CAN_QUEUE;
    ctx->queue[tail] = *frame;
    ctx->count++;
    if (h->base.state != HAL_STATE_RESET && h->callback != NULL) {
        h->callback(h, HAL_EVENT_RX_COMPLETE, h->user_data);
    }
}

/* 注入捕获值，必要时创建上下文。 */
void ros_pc_capture_set(hal_capture_t *h, uint32_t value)
{
    pc_capture_ctx_t *ctx;

    if (h == NULL) {
        return;
    }
    ctx = pc_capture_ctx(h, true);
    if (ctx != NULL) {
        ctx->value = value;
    }
}

/* 注入编码器计数，必要时创建上下文。 */
void ros_pc_encoder_set(hal_encoder_t *h, int32_t count)
{
    pc_encoder_ctx_t *ctx;

    if (h == NULL) {
        return;
    }
    ctx = pc_encoder_ctx(h, true);
    if (ctx != NULL) {
        ctx->count = count;
    }
}

/* 预置从机内存模型，使后续 I2C 读返回预期数据。 */
void ros_pc_i2c_set_mem(uint16_t addr, uint8_t reg, uint8_t value)
{
    if (addr <= 0xFFU) {
        s_i2c_mem[addr][reg] = value;
    }
}

/* 直接设置 RTC 时间，常用于把时间拨到闹钟点以触发回调。 */
void ros_pc_time_set(const hal_rtc_time_t *t)
{
    if (t != NULL) {
        s_rtc_time = *t;
    }
}

/* 返回累计刷新次数，供测试断言喂狗行为。 */
uint32_t ros_pc_wdg_refresh_count(void)
{
    return s_wdg_refresh_count;
}

/* ============================== 测试钩子转发 ============================== */
/*
 * 测试统一包含 pc.h 中的 ros_test_* 声明，
 * 由本文件把调用转发到 ros_pc_* 内部接口。
 */

/* 测试钩子：转发到 ros_pc_reset_state，测试只依赖 pc.h 的 ros_test_* 声明。 */
void ros_test_reset_state(void)
{
    ros_pc_reset_state();
}

/* 测试钩子：推进虚拟毫秒时钟，转发给 PC OS 模块。 */
void ros_test_tick_advance(uint32_t ms)
{
    ros_pc_tick_advance(ms);
}

/* 测试钩子：读取 UART 已发送数据，转发给 pc_uart。 */
uint32_t ros_test_uart_get_tx(hal_uart_t *h, uint8_t *buf, uint32_t cap)
{
    return ros_pc_uart_get_tx(h, buf, cap);
}

/* 测试钩子：向 UART 注入接收数据，转发给 pc_uart。 */
uint32_t ros_test_uart_inject(hal_uart_t *h,
                               const uint8_t *data, uint32_t len)
{
    return ros_pc_uart_inject(h, data, len);
}

/* 测试钩子：注入 ADC 采样值。 */
void ros_test_adc_set(uint8_t channel, uint32_t value)
{
    ros_pc_adc_set(channel, value);
}

/* 测试钩子：注入 ADC 通道量程上限。 */
void ros_test_adc_set_max(uint8_t channel, uint32_t max)
{
    ros_pc_adc_set_max(channel, max);
}

/* 测试钩子：手动触发指定引脚的 EXTI 回调。 */
void ros_test_exti_trigger(uint16_t pin)
{
    ros_pc_exti_trigger(pin);
}

/* 测试钩子：向 CAN 接收队列注入一帧。 */
void ros_test_can_inject(hal_can_t *h, const hal_can_frame_t *frame)
{
    ros_pc_can_inject(h, frame);
}

/* 测试钩子：注入捕获值。 */
void ros_test_capture_set(hal_capture_t *h, uint32_t value)
{
    ros_pc_capture_set(h, value);
}

/* 测试钩子：注入编码器计数。 */
void ros_test_encoder_set(hal_encoder_t *h, int32_t count)
{
    ros_pc_encoder_set(h, count);
}

/* 测试钩子：预置 I2C 从机内存。 */
void ros_test_i2c_set_mem(uint16_t addr, uint8_t reg, uint8_t value)
{
    ros_pc_i2c_set_mem(addr, reg, value);
}

/* 测试钩子：直接设置 RTC 时间。 */
void ros_test_time_set(const hal_rtc_time_t *t)
{
    ros_pc_time_set(t);
}

/* 测试钩子：查询看门狗刷新次数。 */
uint32_t ros_test_wdg_refresh_count(void)
{
    return ros_pc_wdg_refresh_count();
}

/* 测试钩子：查询平台是否执行过复位，转发给 PC OS 模块。 */
bool ros_test_reset_called(void)
{
    return ros_pc_reset_called();
}
