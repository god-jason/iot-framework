/*
 * hal_flash.c - STM32F1 片内 Flash 寄存器实现（不依赖 Cube HAL）
 *
 * F103 中容量产品按 1KB 页擦除；高容量（RCT6 等）按 2KB 页擦除。
 * 本模块只操作主存储区，不处理选项字节与写保护。
 */

#if defined(ROS_STM32_F1)

#include "hal.h"
#include "stm32f10x.h"

#include <string.h>

#ifndef ROS_STM32_FLASH_SIZE
#if defined(STM32F10X_HD) || defined(STM32F10X_XL)
#define ROS_STM32_FLASH_SIZE (256U * 1024U)
#else
#define ROS_STM32_FLASH_SIZE (128U * 1024U)
#endif
#endif

#if defined(STM32F10X_HD) || defined(STM32F10X_XL)
#define STM32_FLASH_PAGE_SIZE   2048U
#else
#define STM32_FLASH_PAGE_SIZE   1024U
#endif
#define STM32_FLASH_HALFWORD    2U

#define STM32_FLASH_CR_PG       (1UL << 0)
#define STM32_FLASH_CR_PER      (1UL << 1)
#define STM32_FLASH_CR_STRT     (1UL << 6)
#define STM32_FLASH_CR_LOCK     (1UL << 7)

#define STM32_FLASH_SR_BSY      (1UL << 0)
#define STM32_FLASH_SR_PGERR    (1UL << 2)
#define STM32_FLASH_SR_WRPRTERR (1UL << 4)
#define STM32_FLASH_SR_EOP      (1UL << 5)

#define STM32_FLASH_TIMEOUT_MS  100U

/* 等待 Flash 操作结束（BSY 清零）。
 * 以 STM32_FLASH_TIMEOUT_MS 为上限，超时返回 HAL_TIMEOUT，否则 HAL_OK。
 * 擦写期间必须等待，避免对同一 bank 重复发起操作。 */
static int stm32_flash_wait_idle(void)
{
    uint32_t start = hal_tick_get();

    while ((FLASH->SR & STM32_FLASH_SR_BSY) != 0U) {
        if ((uint32_t)(hal_tick_get() - start) >= STM32_FLASH_TIMEOUT_MS) {
            return HAL_TIMEOUT;
        }
    }
    return HAL_OK;
}

/* 清除 EOP/PGERR/WRPRTERR 标志（写 1 清零）。
 * 在每次编程/擦除前调用，避免旧标志被误判为新错误。 */
static void stm32_flash_clear_flags(void)
{
    FLASH->SR = STM32_FLASH_SR_EOP | STM32_FLASH_SR_PGERR |
                STM32_FLASH_SR_WRPRTERR;
}

/* 解锁 Flash 编程接口（向 KEYR 依次写两个魔数键）。
 * 已解锁直接返回 HAL_OK；解锁失败返回 HAL_PERMISSION。 */
static int stm32_flash_unlock_internal(void)
{
    if ((FLASH->CR & STM32_FLASH_CR_LOCK) == 0U) {
        return HAL_OK;
    }
    FLASH->KEYR = 0x45670123U;
    FLASH->KEYR = 0xCDEF89ABU;
    return ((FLASH->CR & STM32_FLASH_CR_LOCK) == 0U) ?
           HAL_OK : HAL_PERMISSION;
}

/* 初始化 Flash 句柄并填充容量信息。
 * 前提：仅做软件初始化，不修改 Flash 内容。
 * 填充 start/size/erase_size/program_size 与能力标志；
 * 页大小按容量宏区分（HD/XL 为 2KB，其余 1KB）。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_ALREADY_INIT。 */
int hal_flash_init(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state != HAL_STATE_RESET) {
        return HAL_ALREADY_INIT;
    }

    memset(&handle->info, 0, sizeof(handle->info));
    handle->info.start = (uintptr_t)FLASH_BASE;
    handle->info.size = ROS_STM32_FLASH_SIZE;
    handle->info.erase_size = STM32_FLASH_PAGE_SIZE;
    handle->info.program_size = STM32_FLASH_HALFWORD;
    handle->info.flags = HAL_FLASH_FLAG_READ | HAL_FLASH_FLAG_WRITE |
                         HAL_FLASH_FLAG_ERASE;

    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 反初始化 Flash 句柄，状态置 RESET。
 * 不改动 Flash 内容与锁状态；返回 HAL_OK/HAL_INVALID_PARAM。 */
int hal_flash_deinit(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 获取 Flash 容量信息副本。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_NOT_READY。 */
int hal_flash_get_info(hal_flash_t *handle, hal_flash_info_t *info)
{
    if ((handle == NULL) || (info == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    *info = handle->info;
    return HAL_OK;
}

/* 从片内 Flash 直接内存读取（memcpy）。
 * 校验地址与长度落在 [start, start+size) 内；length 为 0 直接成功。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_NOT_READY。 */
int hal_flash_read(hal_flash_t *handle, uintptr_t address,
                   void *buffer, size_t length)
{
    uintptr_t end;

    if ((handle == NULL) || (buffer == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }

    end = handle->info.start + handle->info.size;
    if ((address < handle->info.start) || (address >= end) ||
        (length > (size_t)(end - address))) {
        return HAL_INVALID_PARAM;
    }

    memcpy(buffer, (const void *)address, length);
    return HAL_OK;
}

/* 按半字（16 位）编程 Flash。
 * 前提：目标区域已擦除；地址需 2 字节对齐。
 * 流程：解锁 -> 置 CR.PG -> 逐半字写（写后半字触发 BSY，需等待）-> 检查
 * PGERR/WRPRTERR -> 清标志 -> 清 PG 并重新上锁。
 * 末端不足半字以 0xFF 补齐；返回 HAL_OK/HAL_INVALID_PARAM/HAL_NOT_READY/
 * HAL_TIMEOUT/HAL_IO_ERROR/HAL_PERMISSION。 */
int hal_flash_write(hal_flash_t *handle, uintptr_t address,
                    const void *buffer, size_t length)
{
    const uint8_t *source = (const uint8_t *)buffer;
    uintptr_t end;
    size_t offset;
    int result = HAL_OK;

    if ((handle == NULL) || (buffer == NULL)) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }

    end = handle->info.start + handle->info.size;
    if ((address < handle->info.start) || (address >= end) ||
        (length > (size_t)(end - address))) {
        return HAL_INVALID_PARAM;
    }
    if ((address % STM32_FLASH_HALFWORD) != 0U) {
        return HAL_INVALID_PARAM;
    }

    result = stm32_flash_unlock_internal();
    if (result != HAL_OK) {
        return result;
    }

    FLASH->CR |= STM32_FLASH_CR_PG;
    stm32_flash_clear_flags();

    for (offset = 0U; offset < length; offset += STM32_FLASH_HALFWORD) {
        uint16_t value = 0xFFFFU;
        size_t chunk = HAL_MIN((size_t)STM32_FLASH_HALFWORD, length - offset);

        memcpy(&value, source + offset, chunk);
        *(volatile uint16_t *)(address + offset) = value;

        result = stm32_flash_wait_idle();
        if (result != HAL_OK) {
            break;
        }
        if ((FLASH->SR & (STM32_FLASH_SR_PGERR |
                          STM32_FLASH_SR_WRPRTERR)) != 0U) {
            result = HAL_IO_ERROR;
            break;
        }
        stm32_flash_clear_flags();
    }

    FLASH->CR &= ~STM32_FLASH_CR_PG;
    stm32_flash_clear_flags();
    FLASH->CR |= STM32_FLASH_CR_LOCK;
    return result;
}

/* 按页擦除 Flash。
 * 前提：address 与 length 都必须按页大小对齐。
 * 流程：解锁 -> 置 CR.PER -> 每页写 AR 并置 STRT 启动 -> 等 BSY -> 检查错误
 * -> 清标志 -> 清 PER 并上锁。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_NOT_READY/HAL_TIMEOUT/HAL_IO_ERROR/
 * HAL_PERMISSION。 */
int hal_flash_erase(hal_flash_t *handle, uintptr_t address, size_t length)
{
    uintptr_t end;
    uintptr_t current;

    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    if (handle->base.state == HAL_STATE_RESET) {
        return HAL_NOT_READY;
    }
    if (length == 0U) {
        return HAL_OK;
    }

    end = handle->info.start + handle->info.size;
    if ((address < handle->info.start) || (address >= end) ||
        (length > (size_t)(end - address))) {
        return HAL_INVALID_PARAM;
    }
    if (((address % STM32_FLASH_PAGE_SIZE) != 0U) ||
        ((length % STM32_FLASH_PAGE_SIZE) != 0U)) {
        return HAL_INVALID_PARAM;
    }

    if (stm32_flash_unlock_internal() != HAL_OK) {
        return HAL_PERMISSION;
    }

    FLASH->CR |= STM32_FLASH_CR_PER;
    stm32_flash_clear_flags();

    for (current = address; current < address + length;
         current += STM32_FLASH_PAGE_SIZE) {
        FLASH->AR = (uint32_t)current;
        FLASH->CR |= STM32_FLASH_CR_STRT;

        if (stm32_flash_wait_idle() != HAL_OK) {
            FLASH->CR &= ~STM32_FLASH_CR_PER;
            FLASH->CR |= STM32_FLASH_CR_LOCK;
            return HAL_TIMEOUT;
        }
        if ((FLASH->SR & (STM32_FLASH_SR_PGERR |
                          STM32_FLASH_SR_WRPRTERR)) != 0U) {
            FLASH->CR &= ~STM32_FLASH_CR_PER;
            FLASH->CR |= STM32_FLASH_CR_LOCK;
            return HAL_IO_ERROR;
        }
        stm32_flash_clear_flags();
    }

    FLASH->CR &= ~STM32_FLASH_CR_PER;
    FLASH->CR |= STM32_FLASH_CR_LOCK;
    return HAL_OK;
}

/* 上锁 Flash 编程接口（置 CR.LOCK）。
 * 返回 HAL_OK/HAL_INVALID_PARAM。 */
int hal_flash_lock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    FLASH->CR |= STM32_FLASH_CR_LOCK;
    return HAL_OK;
}

/* 解锁 Flash 编程接口（写密钥序列）。
 * 返回 HAL_OK/HAL_INVALID_PARAM/HAL_PERMISSION。 */
int hal_flash_unlock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return stm32_flash_unlock_internal();
}

#endif /* ROS_STM32_F1 */
