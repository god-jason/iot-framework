/*
 * hal_flash.c - STM32F4 FLASH HAL 适配
 *
 * 由原单文件 stm32_f4xx.c 按模块拆分。
 */

#if defined(ROS_STM32_F4)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/*
 * 由绝对地址推算 F4 的扇区号。
 * 返回：扇区号（0..11/23，取决于器件容量）。
 * 几何：扇区 0-3 各 16KB，扇区 4 为 64KB，扇区 5 起每个 128KB。
 * 注意：本映射按“相对 FLASH_BASE 的偏移”计算，对 512KB/1MB/2MB 器件通用；
 *       地址超出器件容量时返回值无意义，调用方需先做范围检查。
 */
static uint32_t stm32_flash_sector(uintptr_t address)
{
    uintptr_t offset = address - (uintptr_t)FLASH_BASE;

    if (offset < 0x10000U) {
        return (uint32_t)(offset / 0x4000U);
    }
    if (offset < 0x20000U) {
        return 4U;
    }
    return 5U + (uint32_t)((offset - 0x20000U) / 0x20000U);
}

/*
 * 由扇区号反推扇区起始地址（stm32_flash_sector 的逆运算）。
 * 返回：该扇区的起始地址。
 * 用途：擦除必须从扇区边界开始，用它校验调用者给出的地址是否对齐。
 */
static uintptr_t stm32_flash_sector_start(uint32_t sector)
{
    if (sector < 4U) {
        return (uintptr_t)FLASH_BASE + (uintptr_t)sector * 0x4000U;
    }
    if (sector == 4U) {
        return (uintptr_t)FLASH_BASE + 0x10000U;
    }
    return (uintptr_t)FLASH_BASE + 0x20000U +
           (uintptr_t)(sector - 5U) * 0x20000U;
}

/*
 * 初始化片内 Flash 设备描述（不做任何硬件操作）。
 * 返回：HAL_OK；handle 为空返回 HAL_INVALID_PARAM；
 *       已初始化返回 HAL_ALREADY_INIT。
 * 说明：起始地址取 FLASH_BASE，容量/擦除粒度来自板级宏；
 *       program_size 为 4，表示只支持 32 位字编程（F4 无字节编程）。
 */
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
    handle->info.erase_size = ROS_STM32_FLASH_SECTOR_SIZE;
    handle->info.program_size = 4U;
    handle->info.flags = HAL_FLASH_FLAG_READ | HAL_FLASH_FLAG_WRITE |
                         HAL_FLASH_FLAG_ERASE;

    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 反初始化：仅把公共状态复位，不触碰 Flash 控制器。
 * 返回：HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 * 注意：本适配不维护锁状态，若有未配对的 Unlock，需自行调用 hal_flash_lock。
 */
int hal_flash_deinit(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/*
 * 取 Flash 几何信息（起始地址、容量、擦除/编程粒度、支持的操作位）。
 * 返回：HAL_OK；指针为空返回 HAL_INVALID_PARAM；未初始化返回 HAL_NOT_READY。
 */
int hal_flash_get_info(hal_flash_t *handle,
                                  hal_flash_info_t *info)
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

/*
 * 从片内 Flash 读取数据。
 * 返回：HAL_OK；地址越界/跨越容量末尾返回 HAL_INVALID_PARAM。
 * 说明：Flash 已映射到地址空间，直接 memcpy 即可，无需解锁；
 *       读取期间若同一区域正在擦写会得到未定义数据，调用方需自行保证互斥。
 */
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

/*
 * 以 32 位字为单位写入 Flash（调用前后自动解锁/加锁）。
 * 参数：address 必须 4 字节对齐；长度可非 4 的倍数，末尾不足 4 字节以
 *       0xFF 补齐后整字写入。
 * 返回：HAL_OK；越界或未对齐返回 HAL_INVALID_PARAM；解锁失败返回 HAL_ERROR；
 *       编程失败（未擦除、写保护、掉压）返回 HAL_IO_ERROR。
 * 硬件：NOR Flash 只能把 1 写成 0，目标区域必须先擦除；写入目标地址的
 *       旧值非 0xFF 时结果会是按位与，需先确认已擦除。
 * 约束：写 Flash 期间取指/取常量会停滞（F4 单 bank），中断向量若位于
 *       同一 bank 会延迟响应，实时任务需评估停顿时间。
 */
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
    if ((address % 4U) != 0U) {
        return HAL_INVALID_PARAM;
    }

    if (HAL_FLASH_Unlock() != HAL_OK) {
        return HAL_ERROR;
    }

    for (offset = 0U; offset < length; offset += 4U) {
        uint32_t value = 0xFFFFFFFFU;
        size_t chunk = HAL_MIN((size_t)4U, length - offset);

        memcpy(&value, source + offset, chunk);
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_WORD,
                              address + offset,
                              (uint64_t)value) != HAL_OK) {
            result = HAL_IO_ERROR;
            break;
        }
    }

    (void)HAL_FLASH_Lock();
    return result;
}

/*
 * 按扇区擦除 Flash（可跨多个扇区）。
 * 参数：address 必须是扇区起始地址；length 覆盖的最后一个字节决定末扇区。
 * 返回：HAL_OK；地址未对齐扇区边界、越界或末扇区超出容量返回
 *       HAL_INVALID_PARAM；擦除失败返回 HAL_IO_ERROR。
 * 硬件：电压范围固定为 RANGE_3（2.7V~3.6V），若板级供电为 2.7V 以下
 *       需要改成 RANGE_2，否则擦除结果不可靠。
 * 时序：扇区擦除为毫秒级（128KB 扇区显著更慢），期间 CPU 取指停摆，
 *       不可在擦除期间执行位于同一 bank 的代码。
 */
int hal_flash_erase(hal_flash_t *handle, uintptr_t address,
                               size_t length)
{
    FLASH_EraseInitTypeDef erase;
    uint32_t page_error = 0U;
    uintptr_t end;
    uint32_t first_sector;
    uint32_t last_sector;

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

    first_sector = stm32_flash_sector(address);
    last_sector = stm32_flash_sector(address + length - 1U);
    if (address != stm32_flash_sector_start(first_sector)) {
        return HAL_INVALID_PARAM;
    }
    if (stm32_flash_sector_start(last_sector) >= end) {
        return HAL_INVALID_PARAM;
    }

    memset(&erase, 0, sizeof(erase));
    erase.TypeErase = FLASH_TYPEERASE_SECTORS;
    erase.Sector = first_sector;
    erase.NbSectors = last_sector - first_sector + 1U;
    erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;

    if (HAL_FLASH_Unlock() != HAL_OK) {
        return HAL_ERROR;
    }

    if (HAL_FLASHEx_Erase(&erase, &page_error) != HAL_OK) {
        (void)HAL_FLASH_Lock();
        return HAL_IO_ERROR;
    }

    (void)HAL_FLASH_Lock();
    return HAL_OK;
}

/*
 * 手动加锁 Flash（置 LOCK 位，禁止编程/擦除）。
 * 返回：HAL_OK；handle 为空返回 HAL_INVALID_PARAM。
 * 说明：与 hal_flash_unlock 成对使用；hal_flash_write/erase 内部已自带加锁。
 */
int hal_flash_lock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    (void)HAL_FLASH_Lock();
    return HAL_OK;
}

/*
 * 手动解锁 Flash（依次写 KEY1/KEY2）。
 * 返回：Cube 状态映射后的结果；handle 为空返回 HAL_INVALID_PARAM。
 * 注意：解锁后若长期不锁，误写会直接损坏程序区，操作完应立即 lock。
 */
int hal_flash_unlock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return ros_cube_status(HAL_FLASH_Unlock());
}


#endif /* ROS_STM32_F4 */
