#include "at24cxx.h"
#include "ros.h"
#include "common.h"

typedef struct {
    uint32_t capacity;
    uint16_t page_size;
} at24cxx_model_info_t;

static const at24cxx_model_info_t s_model_info[] = {
    { 128U,    8U   },   /* 01  */
    { 256U,    8U   },   /* 02  */
    { 512U,    16U  },   /* 04  */
    { 1024U,   16U  },   /* 08  */
    { 2048U,   16U  },   /* 16  */
    { 4096U,   32U  },   /* 32  */
    { 8192U,   32U  },   /* 64  */
    { 16384U,  64U  },   /* 128 */
    { 32768U,  64U  },   /* 256 */
    { 65536U,  128U }    /* 512 */
};

/*
 * 初始化 AT24Cxx 系列 EEPROM（I2C 地址默认按型号决定）。
 * 根据型号从 s_model_info 查表得到容量与页大小，写入默认写周期延时 5ms，
 * 然后探测器件应答。
 * handle：驱动句柄；i2c：已初始化的 I2C 总线；address：器件地址，0 用默认值；
 * model：型号枚举。
 * 返回 HAL_OK；参数/型号越界 HAL_INVALID_PARAM；无应答 HAL_NOT_FOUND。
 * 前置条件：i2c 总线已完成 HAL 层初始化。
 */
int at24cxx_init(at24cxx_handle_t *handle, hal_i2c_t *i2c,
                 uint16_t address, at24cxx_model_e model)
{
    if (handle == NULL || i2c == NULL || (uint32_t)model >= (sizeof(s_model_info)/sizeof((s_model_info)[0]))) {
        return (int)HAL_INVALID_PARAM;
    }

    handle->i2c.handle = i2c;
    handle->i2c.address = (address != 0U) ? address : AT24CXX_DEFAULT_ADDRESS;
    handle->i2c.timeout_ms = HAL_I2C_TIMEOUT_DEFAULT;
    handle->model = model;
    handle->capacity = s_model_info[model].capacity;
    handle->page_size = s_model_info[model].page_size;
    handle->write_delay_ms = 5U;
    handle->initialized = false;

    if (hal_i2c_dev_probe(&handle->i2c) != HAL_OK) {
        LOG_ERROR("at24cxx", "probe failed at 0x%02X", handle->i2c.address);
        return (int)HAL_NOT_FOUND;
    }

    handle->initialized = true;
    LOG_INFO("at24cxx", "init ok, capacity=%u B, page=%u B",
          (unsigned)handle->capacity, (unsigned)handle->page_size);
    return HAL_OK;
}

/*
 * 反初始化 AT24Cxx：清除初始化标志并解除 I2C 绑定。
 * handle：驱动句柄。返回 HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 */
int at24cxx_deinit(at24cxx_handle_t *handle)
{
    if (handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    handle->initialized = false;
    handle->i2c.handle = NULL;
    return HAL_OK;
}

/*
 * 查询器件是否应答（EEPROM 内部写周期期间不应答）。
 * handle：驱动句柄。
 * 返回 1 表示就绪、0 表示未应答；参数非法返回 HAL_INVALID_PARAM。
 */
int at24cxx_is_ready(at24cxx_handle_t *handle)
{
    if (handle == NULL || handle->i2c.handle == NULL) {
        return (int)HAL_INVALID_PARAM;
    }
    return (hal_i2c_dev_probe(&handle->i2c) == HAL_OK) ? 1 : 0;
}

/*
 * 等待 EEPROM 完成内部写周期（应答轮询），超时阈值 = write_delay_ms * 4 + 20ms。
 * handle：驱动句柄。返回 HAL_OK 或 HAL_TIMEOUT。
 */
static int at24cxx_wait_ready(at24cxx_handle_t *handle)
{
    uint32_t start = hal_tick_get();

    for (;;) {
        if (at24cxx_is_ready(handle) == 1) {
            return HAL_OK;
        }
        if ((uint32_t)(hal_tick_get() - start) > handle->write_delay_ms * 4U + 20U) {
            return (int)HAL_TIMEOUT;
        }
        ros_sleep_ms(1U);
    }
}

/* 24C01~24C16（<=2KB）只有 1 字节字地址；更大的型号才用 2 字节地址。
 * 若对小容量器件发 2 字节地址，第二字节会被器件当作数据首字节。 */
static bool at24cxx_addr_is_8bit(const at24cxx_handle_t *handle)
{
    return handle->capacity <= 2048U;
}

/*
 * 从 EEPROM 指定地址读取 len 字节。
 * 24C01~24C16（容量 ≤2KB）使用 1 字节字地址，其余型号使用 2 字节地址。
 * handle：驱动句柄；address：字节地址；data：输出缓冲；len：读取长度。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；越界 HAL_OVERFLOW；I2C 错误透传。
 */
int at24cxx_read(at24cxx_handle_t *handle, uint32_t address, uint8_t *data, size_t len)
{
    if (handle == NULL || data == NULL || len == 0U || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity || len > handle->capacity - address) {
        return (int)HAL_OVERFLOW;
    }
    if (at24cxx_addr_is_8bit(handle)) {
        return hal_i2c_dev_read_reg(&handle->i2c, (uint8_t)address, data, len);
    }
    return hal_i2c_dev_read_reg16(&handle->i2c, (uint16_t)address, data, len);
}

/*
 * 从 EEPROM 指定地址写入 len 字节，按页边界自动拆分，每页写完等待内部写周期。
 * 跨页写会导致页内回卷，因此必须按 page_size 对齐切块。
 * handle：驱动句柄；address：起始字节地址；data：待写数据；len：长度。
 * 返回 HAL_OK；参数非法 HAL_INVALID_PARAM；越界 HAL_OVERFLOW；
 * 写周期等待超时 HAL_TIMEOUT；I2C 错误透传。
 */
int at24cxx_write(at24cxx_handle_t *handle, uint32_t address,
                  const uint8_t *data, size_t len)
{
    size_t written = 0U;

    if (handle == NULL || data == NULL || len == 0U || !handle->initialized) {
        return (int)HAL_INVALID_PARAM;
    }
    if (address >= handle->capacity || len > handle->capacity - address) {
        return (int)HAL_OVERFLOW;
    }

    while (written < len) {
        uint32_t current = address + (uint32_t)written;
        uint32_t page_room = handle->page_size - (current % handle->page_size);
        size_t chunk = len - written;
        int ret;

        if (chunk > page_room) {
            chunk = page_room;
        }

        if (at24cxx_addr_is_8bit(handle)) {
            ret = hal_i2c_dev_write_reg(&handle->i2c, (uint8_t)current,
                                        &data[written], chunk);
        } else {
            ret = hal_i2c_dev_write_reg16(&handle->i2c, (uint16_t)current,
                                          &data[written], chunk);
        }
        if (ret != HAL_OK) {
            return ret;
        }

        if (at24cxx_wait_ready(handle) != HAL_OK) {
            return (int)HAL_TIMEOUT;
        }
        written += chunk;
    }
    return HAL_OK;
}
