#include "max6675.h"
#include "max6675_register.h"
#include "ros.h"
#include "common.h"

/*
 * 初始化 MAX6675 热电偶测温芯片（SPI 接口）。
 * 绑定 SPI 设备与片选，先取消选中；器件无 ID 寄存器无法探测，
 * 因此等待一次转换周期（220ms）后再认为可用。
 * handle：驱动句柄；spi：已初始化的 SPI 总线；cs：片选引脚（0 表示由平台管理）。
 * 返回 HAL_OK；参数为空 HAL_INVALID_PARAM。
 * 前置条件：spi 总线已完成 HAL 层初始化。
 */
int max6675_init(max6675_handle_t *handle, hal_spi_t *spi, uint16_t cs)
{
    if (handle == NULL || spi == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->spi.handle = spi;
    handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->initialized = false;

    if (cs != 0U) {
        hal_spi_dev_deselect(&handle->spi);
    }

    /* 器件无 ID 寄存器，无法探测；等待首次转换完成 */
    ros_sleep_ms(MAX6675_CONV_DELAY_MS);

    handle->initialized = true;
    LOG_INFO("max6675", "init ok");
    return HAL_OK;
}

/*
 * 反初始化 MAX6675：取消片选并解除 SPI 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空 HAL_INVALID_PARAM；未初始化 HAL_NOT_READY。
 */
int max6675_deinit(max6675_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (!handle->initialized) {
        return (int)HAL_NOT_READY;
    }
    if (handle->spi.cs != 0U) {
        hal_spi_dev_deselect(&handle->spi);
    }
    handle->initialized = false;
    handle->spi.handle = NULL;
    return HAL_OK;
}

/*
 * 通过 SPI 读取 16 位原始数据帧：拉低片选，发送 2 字节 0xFF 同时收 2 字节，再释放片选。
 * 返回帧为 D15..D0，其中 D14..D3 为 12 位温度、D2 为热电偶开路标志。
 * handle：驱动句柄；raw：输出原始帧（大端）。
 * 返回 HAL_OK；参数非法或未初始化 HAL_INVALID_PARAM；SPI 传输失败 HAL_IO_ERROR。
 */
int max6675_read_raw(max6675_handle_t *handle, uint16_t *raw)
{
    uint8_t tx[MAX6675_FRAME_SIZE] = { 0xFFU, 0xFFU };
    uint8_t rx[MAX6675_FRAME_SIZE] = { 0U, 0U };
    int ret;

    if (handle == NULL || raw == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    hal_spi_dev_select(&handle->spi);
    ret = hal_spi_dev_transfer(&handle->spi, tx, rx, MAX6675_FRAME_SIZE);
    hal_spi_dev_deselect(&handle->spi);
    if (ret != HAL_OK) {
        LOG_ERROR("max6675", "spi transfer failed: %d", ret);
        return (int)HAL_IO_ERROR;
    }

    *raw = (uint16_t)(((uint16_t)rx[0] << 8) | (uint16_t)rx[1]);
    return HAL_OK;
}

/*
 * 读取温度（℃）：先读原始帧，bit2=1 表示热电偶开路（未接或断线）；
 * 温度 = (raw >> 3) * 0.25，12 位分辨率对应 0.25℃/LSB。
 * handle：驱动句柄；celsius：输出温度。
 * 返回 HAL_OK；celsius 为空 HAL_INVALID_PARAM；热电偶开路 HAL_HW_ERROR；
 * 其余错误透传自 max6675_read_raw()。
 */
int max6675_read(max6675_handle_t *handle, float *celsius)
{
    uint16_t raw = 0U;
    int ret;

    if (celsius == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    ret = max6675_read_raw(handle, &raw);
    if (ret != HAL_OK) {
        return ret;
    }

    /* bit2 = 1 表示热电偶开路（未接或断线） */
    if ((raw & MAX6675_DATA_MASK) != 0U) {
        LOG_ERROR("max6675", "thermocouple open");
        return (int)HAL_HW_ERROR;
    }

    *celsius = (float)(raw >> MAX6675_TEMP_SHIFT) * MAX6675_LSB_CELSIUS;
    return HAL_OK;
}
