#include "w25qxx.h"
#include "w25qxx_register.h"
#include "ros.h"
#include "common.h"

/* 发送“命令 + 3 字节地址”（大端），调用前片选需已有效。 */
static int w25qxx_send_cmd_addr(w25qxx_handle_t *handle, uint8_t cmd, uint32_t address)
{
    uint8_t buf[4];

    buf[0] = cmd;
    buf[1] = (uint8_t)((address >> 16) & 0xFFU);
    buf[2] = (uint8_t)((address >> 8) & 0xFFU);
    buf[3] = (uint8_t)(address & 0xFFU);
    return hal_spi_dev_write(&handle->spi, buf, sizeof(buf));
}

/* 发送写使能（WREN）命令；每次页编程/擦除前都必须调用。 */
static int w25qxx_write_enable(w25qxx_handle_t *handle)
{
    uint8_t cmd = W25QXX_CMD_WRITE_ENABLE;

    return hal_spi_dev_write_cs(&handle->spi, &cmd, 1U);
}

/* 读状态寄存器 1（含 BUSY 位与写保护位）。 */
static int w25qxx_read_status(w25qxx_handle_t *handle, uint8_t *status)
{
    uint8_t cmd = W25QXX_CMD_READ_STATUS1;

    if (status == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    hal_spi_dev_select(&handle->spi);
    if (hal_spi_dev_write(&handle->spi, &cmd, 1U) != HAL_OK ||
        hal_spi_dev_read(&handle->spi, status, 1U) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);
    return HAL_OK;
}

/* 轮询状态寄存器 BUSY 位直到空闲；超时 timeout_ms 返回 HAL_TIMEOUT。
 * 前提：驱动已初始化；返回 HAL_INVALID_PARAM/HAL_IO_ERROR/HAL_TIMEOUT/HAL_OK。
 */
int w25qxx_wait_busy(w25qxx_handle_t *handle, uint32_t timeout_ms)
{
    uint32_t start;
    uint8_t status = 0U;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }

    start = hal_tick_get();
    for (;;) {
        if (w25qxx_read_status(handle, &status) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
        if ((status & W25QXX_STATUS_BUSY) == 0U) {
            return HAL_OK;
        }
        if ((uint32_t)(hal_tick_get() - start) > timeout_ms) {
            LOG_ERROR("w25qxx", "busy timeout");
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1U);
    }
}

/* 读 JEDEC ID（0x9F）：3 字节，依次为制造商、存储类型、容量 ID。 */
int w25qxx_read_id(w25qxx_handle_t *handle, w25qxx_id_t *id)
{
    uint8_t cmd = W25QXX_CMD_READ_ID;
    uint8_t buf[3];

    if (handle == NULL || id == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    hal_spi_dev_select(&handle->spi);
    if (hal_spi_dev_write(&handle->spi, &cmd, 1U) != HAL_OK ||
        hal_spi_dev_read(&handle->spi, buf, sizeof(buf)) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);

    id->manufacturer = buf[0];
    id->memory_type = buf[1];
    id->capacity_id = buf[2];
    return HAL_OK;
}

/* 初始化 W25Q 系列 SPI Flash（cs 为 0 时由 SPI 外设管理片选）。
 * 流程：释放掉电（Release Power-Down）+ 等待 1ms -> 读 JEDEC ID
 * -> 校验制造商 0xEF（Winbond）-> 容量 = 2^capacity_id 字节。
 * 本驱动仅支持 3 字节地址，capacity_id > 0x18（>16MB）时返回 HAL_NOT_SUPPORTED。
 * 返回 HAL_INVALID_PARAM/HAL_NOT_FOUND/HAL_NOT_SUPPORTED/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_init(w25qxx_handle_t *handle, hal_spi_t *spi, uint16_t cs)
{
    uint8_t status = 0U;
    uint8_t cmd = W25QXX_CMD_RELEASE_PD;

    if (handle == NULL || spi == NULL) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->spi.handle = spi;
    handle->spi.cs = cs;
    handle->spi.timeout_ms = HAL_SPI_TIMEOUT_DEFAULT;
    handle->capacity = 0U;
    handle->initialized = false;

    if (cs != 0U) {
        if (hal_gpio_config_output(cs, HAL_GPIO_HIGH) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }
    }

    (void)hal_spi_dev_write_cs(&handle->spi, &cmd, 1U);
    ros_sleep_ms(1U);

    if (w25qxx_read_id(handle, &handle->id) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (handle->id.manufacturer != 0xEFU) {
        LOG_ERROR("w25qxx", "unknown manufacturer 0x%02X", handle->id.manufacturer);
        return (int)HAL_NOT_FOUND;
    }

    /* capacity_id 为 2 的幂次（字节）。命令地址固定 3 字节，
     * 超过 16MB（capacity_id > 0x18）的器件需要 4 字节地址模式，
     * 否则高位地址会被截断、边界检查反而放行非法访问。 */
    if (handle->id.capacity_id > 0x18U) {
        LOG_ERROR("w25qxx", "capacity_id 0x%02X needs 4-byte addressing (unsupported)",
              handle->id.capacity_id);
        return (int)HAL_NOT_SUPPORTED;
    }
    handle->capacity = (handle->id.capacity_id < 32U)
                           ? (1UL << handle->id.capacity_id)
                           : 0U;

    handle->initialized = true;

    (void)w25qxx_read_status(handle, &status);
    LOG_INFO("w25qxx", "init ok: %02X %02X %02X, %u KB",
          handle->id.manufacturer, handle->id.memory_type, handle->id.capacity_id,
          (unsigned)(handle->capacity / 1024U));
    return HAL_OK;
}

/* 反初始化：发送掉电命令（Deep Power-Down）并清除初始化标志。 */
int w25qxx_deinit(w25qxx_handle_t *handle)
{
    uint8_t cmd = W25QXX_CMD_POWER_DOWN;

    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    if (handle->spi.handle != NULL) {
        (void)hal_spi_dev_write_cs(&handle->spi, &cmd, 1U);
    }
    handle->initialized = false;
    return HAL_OK;
}

/* 从指定地址连续读数据（READ_DATA 0x03）。
 * 越界（address >= capacity 或 len 超出剩余空间）返回 HAL_OVERFLOW。
 * 返回 HAL_INVALID_PARAM/HAL_OVERFLOW/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_read(w25qxx_handle_t *handle, uint32_t address, void *data, size_t len)
{
    if (handle == NULL || data == NULL || len == 0U || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity || len > handle->capacity - address) {
        return (int)HAL_OVERFLOW;
    }

    hal_spi_dev_select(&handle->spi);
    if (w25qxx_send_cmd_addr(handle, W25QXX_CMD_READ_DATA, address) != HAL_OK ||
        hal_spi_dev_read(&handle->spi, (uint8_t *)data, len) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);
    return HAL_OK;
}

/* 从指定地址写入数据（页编程 0x02）。
 * 自动按 W25QXX_PAGE_SIZE 分页：每页先 WREN 再编程，并等待编程完成
 * （超时 W25QXX_PAGE_PROGRAM_MS）。注意写入前对应区域需已擦除。
 * 越界返回 HAL_OVERFLOW；返回 HAL_INVALID_PARAM/HAL_OVERFLOW/HAL_TIMEOUT/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_write(w25qxx_handle_t *handle, uint32_t address, const void *data, size_t len)
{
    const uint8_t *src = (const uint8_t *)data;
    size_t written = 0U;

    if (handle == NULL || data == NULL || len == 0U || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity || len > handle->capacity - address) {
        return (int)HAL_OVERFLOW;
    }

    while (written < len) {
        uint32_t current = address + (uint32_t)written;
        size_t page_room = W25QXX_PAGE_SIZE - (current % W25QXX_PAGE_SIZE);
        size_t chunk = len - written;
        int ret;

        if (chunk > page_room) {
            chunk = page_room;
        }

        if (w25qxx_write_enable(handle) != HAL_OK) {
            return (int)HAL_IO_ERROR;
        }

        hal_spi_dev_select(&handle->spi);
        if (w25qxx_send_cmd_addr(handle, W25QXX_CMD_PAGE_PROGRAM, current) != HAL_OK ||
            hal_spi_dev_write(&handle->spi, &src[written], chunk) != HAL_OK) {
            hal_spi_dev_deselect(&handle->spi);
            return (int)HAL_IO_ERROR;
        }
        hal_spi_dev_deselect(&handle->spi);

        ret = w25qxx_wait_busy(handle, W25QXX_PAGE_PROGRAM_MS);
        if (ret != HAL_OK) {
            return ret;
        }
        written += chunk;
    }
    return HAL_OK;
}

/* 擦除一个扇区（4KB，命令 0x20）：地址自动向下对齐到扇区边界，
 * 擦除前发送 WREN，擦除后等待 W25QXX_SECTOR_ERASE_MS。
 * 返回 HAL_INVALID_PARAM/HAL_OVERFLOW/HAL_TIMEOUT/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_erase_sector(w25qxx_handle_t *handle, uint32_t address)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity) {
        return (int)HAL_OVERFLOW;
    }
    address &= ~(uint32_t)(W25QXX_SECTOR_SIZE - 1U);

    if (w25qxx_write_enable(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    hal_spi_dev_select(&handle->spi);
    if (w25qxx_send_cmd_addr(handle, W25QXX_CMD_SECTOR_ERASE, address) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);

    return w25qxx_wait_busy(handle, W25QXX_SECTOR_ERASE_MS);
}

/* 擦除一个 64KB 块（命令 0xD8）：地址向下对齐到块边界，
 * 擦除后等待 W25QXX_BLOCK_ERASE_MS。
 * 返回 HAL_INVALID_PARAM/HAL_OVERFLOW/HAL_TIMEOUT/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_erase_block(w25qxx_handle_t *handle, uint32_t address)
{
    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity) {
        return (int)HAL_OVERFLOW;
    }
    address &= ~(uint32_t)(W25QXX_BLOCK_SIZE - 1U);

    if (w25qxx_write_enable(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }

    hal_spi_dev_select(&handle->spi);
    if (w25qxx_send_cmd_addr(handle, W25QXX_CMD_BLOCK_ERASE_64K, address) != HAL_OK) {
        hal_spi_dev_deselect(&handle->spi);
        return (int)HAL_IO_ERROR;
    }
    hal_spi_dev_deselect(&handle->spi);

    return w25qxx_wait_busy(handle, W25QXX_BLOCK_ERASE_MS);
}

/* 整片擦除（命令 0xC7），耗时较长，等待上限 W25QXX_CHIP_ERASE_MS。
 * 返回 HAL_INVALID_PARAM/HAL_TIMEOUT/HAL_IO_ERROR/HAL_OK。
 */
int w25qxx_erase_chip(w25qxx_handle_t *handle)
{
    uint8_t cmd = W25QXX_CMD_CHIP_ERASE;

    if (handle == NULL || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (w25qxx_write_enable(handle) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    if (hal_spi_dev_write_cs(&handle->spi, &cmd, 1U) != HAL_OK) {
        return (int)HAL_IO_ERROR;
    }
    return w25qxx_wait_busy(handle, W25QXX_CHIP_ERASE_MS);
}
