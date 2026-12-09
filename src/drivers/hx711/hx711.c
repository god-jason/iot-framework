#include "hx711.h"
#include "hx711_register.h"
#include "ros.h"
#include "common.h"

/* 通道/增益对应的总时钟数（24 数据位 + 选择脉冲） */
/*
 * 把增益枚举映射为一次读取所需的总时钟数（24 个数据位 + 1~3 个通道/增益选择脉冲）。
 * gain：增益枚举；未识别值回退为 A 通道 128 增益。
 * 返回总脉冲数。
 */
static uint8_t hx711_gain_pulses(hx711_gain_e gain)
{
    switch (gain) {
    case HX711_GAIN_B_32:
        return (uint8_t)HX711_PULSES_B_GAIN_32;
    case HX711_GAIN_A_64:
        return (uint8_t)HX711_PULSES_A_GAIN_64;
    case HX711_GAIN_A_128:
    default:
        return (uint8_t)HX711_PULSES_A_GAIN_128;
    }
}

/*
 * 设置 SCK 时钟线电平（失败不处理）。
 * handle：驱动句柄；level：目标电平。
 */
static void hx711_sck(hx711_handle_t *handle, hal_gpio_level_e level)
{
    (void)hal_gpio_write(handle->sck, level);
}

/*
 * 等待转换完成：DOUT 被拉低表示数据就绪。
 * handle：驱动句柄；timeout_ms：等待超时。
 * 返回 HAL_OK 或 HAL_TIMEOUT；GPIO 读失败 HAL_IO_ERROR。
 */
static int hx711_wait_ready(hx711_handle_t *handle, uint32_t timeout_ms)
{
    uint32_t start = hal_tick_get();

    for (;;) {
        int level = hal_gpio_read_level(handle->dout);

        if (level < 0) {
            return (int)HAL_IO_ERROR;
        }
        if (level == 0) {
            return HAL_OK;   /* DOUT 拉低表示转换完成 */
        }
        if ((uint32_t)(hal_tick_get() - start) > timeout_ms) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1);
    }
}

/*
 * 初始化 HX711 称重 ADC：SCK 配置为低电平输出，DOUT 配置为上拉输入；
 * 默认增益 A 通道 128、偏移 0、比例系数 1.0，并等待上电稳定（HX711_POWER_ON_MS）。
 * handle：驱动句柄；sck/dout：引脚，不能为 0 且不能相同。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；GPIO 配置失败 HAL_IO_ERROR。
 */
int hx711_init(hx711_handle_t *handle, uint16_t sck, uint16_t dout)
{
    if (handle == NULL || sck == 0U || dout == 0U || sck == dout) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->sck = sck;
    handle->dout = dout;
    handle->gain = HX711_GAIN_A_128;
    handle->offset = HX711_DEFAULT_OFFSET;
    handle->scale = HX711_DEFAULT_SCALE;
    handle->initialized = false;

    if (hal_gpio_config_output(sck, HAL_GPIO_LOW) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (hal_gpio_config_input(dout, HAL_GPIO_PULLUP) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    ros_sleep_ms(HX711_POWER_ON_MS);
    handle->initialized = true;
    LOG_INFO("hx711", "init ok: sck=%u dout=%u",
          (unsigned)HAL_PIN_GET_INDEX(sck), (unsigned)HAL_PIN_GET_INDEX(dout));
    return HAL_OK;
}

/*
 * 反初始化 HX711：SCK 拉低并释放 SCK/DOUT 引脚。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM。
 */
int hx711_deinit(hx711_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->initialized) {
        hx711_sck(handle, HAL_GPIO_LOW);
        (void)hal_pin_deinit(handle->sck);
        (void)hal_pin_deinit(handle->dout);
    }
    handle->initialized = false;
    return HAL_OK;
}

/*
 * 查询是否已有转换结果：DOUT 为低表示就绪。
 * handle：驱动句柄。返回 1 就绪、0 未就绪；参数非法 HAL_INVALID_PARAM；
 * GPIO 读失败 HAL_IO_ERROR。
 */
int hx711_is_ready(hx711_handle_t *handle)
{
    int level;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    level = hal_gpio_read_level(handle->dout);
    if (level < 0) {
        return (int)HAL_IO_ERROR;
    }
    return (level == 0) ? 1 : 0;
}

/*
 * 设置下一次读取生效的通道/增益（A 通道 128/64、B 通道 32）。
 * handle：驱动句柄；gain：增益枚举。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int hx711_set_gain(hx711_handle_t *handle, hx711_gain_e gain)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (gain != HX711_GAIN_A_128 && gain != HX711_GAIN_A_64 && gain != HX711_GAIN_B_32) {
        return (int)HAL_INVALID_PARAM;
    }
    /* 增益在本次读取的尾部脉冲中生效 */
    handle->gain = gain;
    return HAL_OK;
}

/*
 * 读取一次 24 位转换结果（有符号）。
 * 先等待 DOUT 就绪，再以 SCK 高/低各 1us 的时序读出 24 位（高位在前）；
 * 随后补 1~3 个脉冲，用于选择下一次转换的通道与增益；
 * 最后把 24 位补码符号扩展为 int32。
 * handle：驱动句柄；raw：输出原始值。
 * 返回 HAL_OK；参数非法/未初始化 HAL_INVALID_PARAM；就绪等待超时 HAL_TIMEOUT；
 * GPIO 读失败 HAL_IO_ERROR。
 */
int hx711_read_raw(hx711_handle_t *handle, int32_t *raw)
{
    uint32_t value = 0U;
    uint8_t pulses;
    uint8_t i;
    int ret;

    if (handle == NULL || raw == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = hx711_wait_ready(handle, HX711_READY_TIMEOUT_MS);
    if (ret != HAL_OK) {
        return ret;
    }

    /* 24 个时钟读出转换结果，高位在前（SCK 高/低各 1us，规格要求 <60us） */
    for (i = 0U; i < HX711_DATA_BITS; i++) {
        int level;

        hx711_sck(handle, HAL_GPIO_HIGH);
        hal_delay_us(1);
        level = hal_gpio_read_level(handle->dout);
        if (level < 0) {
            hx711_sck(handle, HAL_GPIO_LOW);
            return (int)HAL_IO_ERROR;
        }
        value = (value << 1) | ((level != 0) ? 1UL : 0UL);
        hx711_sck(handle, HAL_GPIO_LOW);
        hal_delay_us(1);
    }

    /* 附加 1~3 个脉冲，选择下一次转换的通道与增益 */
    pulses = (uint8_t)(hx711_gain_pulses(handle->gain) - HX711_DATA_BITS);
    for (i = 0U; i < pulses; i++) {
        hx711_sck(handle, HAL_GPIO_HIGH);
        hal_delay_us(1);
        hx711_sck(handle, HAL_GPIO_LOW);
        hal_delay_us(1);
    }

    /* 24 位补码扩展为 int32 */
    if ((value & HX711_DATA_SIGN_BIT) != 0U) {
        value |= HX711_DATA_SIGN_EXT;
    }
    *raw = (int32_t)value;
    return HAL_OK;
}

/*
 * 连续采样 times 次取算术平均，用于抑制噪声。
 * handle：驱动句柄；times：采样次数（>0）；raw：输出平均值。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；采样失败透传。
 */
int hx711_read_average(hx711_handle_t *handle, uint8_t times, int32_t *raw)
{
    int64_t sum = 0;
    uint8_t i;

    if (handle == NULL || raw == NULL || !handle->initialized || times == 0U) {
        return (int)HAL_INVALID_PARAM;
    }

    for (i = 0U; i < times; i++) {
        int32_t value = 0;
        int ret = hx711_read_raw(handle, &value);

        if (ret != HAL_OK) {
            return ret;
        }
        sum += value;
    }
    *raw = (int32_t)(sum / (int32_t)times);
    return HAL_OK;
}

/*
 * 设置零点偏移（原始码值），重量 = (raw - offset) / scale。
 * handle：驱动句柄；offset：偏移值。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int hx711_set_offset(hx711_handle_t *handle, int32_t offset)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->offset = offset;
    return HAL_OK;
}

/*
 * 设置比例系数（每单位重量对应的原始码差），不能为 0。
 * handle：驱动句柄；scale：比例系数。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM。
 */
int hx711_set_scale(hx711_handle_t *handle, float scale)
{
    if (handle == NULL || !handle->initialized || scale == 0.0f) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->scale = scale;
    return HAL_OK;
}

/*
 * 去皮：采样 times 次取平均并作为新的零点偏移。
 * handle：驱动句柄；times：采样次数（>0）。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；采样失败透传。
 */
int hx711_tare(hx711_handle_t *handle, uint8_t times)
{
    int32_t raw = 0;
    int ret;

    if (handle == NULL || !handle->initialized || times == 0U) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = hx711_read_average(handle, times, &raw);
    if (ret != HAL_OK) {
        return ret;
    }
    handle->offset = raw;
    return HAL_OK;
}

/*
 * 读取重量：weight = (raw - offset) / scale。
 * handle：驱动句柄；weight：输出重量（单位由 scale 决定）。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；读取失败透传。
 */
int hx711_read(hx711_handle_t *handle, float *weight)
{
    int32_t raw = 0;
    int ret;

    if (handle == NULL || weight == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = hx711_read_raw(handle, &raw);
    if (ret != HAL_OK) {
        return ret;
    }
    *weight = (float)(raw - handle->offset) / handle->scale;
    return HAL_OK;
}
