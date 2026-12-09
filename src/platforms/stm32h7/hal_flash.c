/*
 * hal_flash.c - STM32H7 FLASH HAL 适配（HAL2）
 *
 * H7 的 Flash 按 128KB 扇区、双 Bank 组织，写入粒度为 256 位 FlashWord
 * （32 字节）。本模块按公共 hal_flash 接口做最小封装，未启用 ECC 校验与
 * 写保护选项字节。
 */

#if defined(ROS_STM32_H7)

#include "hal.h"
#include "stm32.h"
#include "stm32_cube.h"
#include "stm32_internal.h"

#include <string.h>

/* 以下三个常量按 H743/H750 这类“128KB 扇区、1MB 单 Bank、FlashWord 32B”
 * 的 H7 器件取值；H723/H725 等采用 8KB 扇区的型号不能直接套用，
 * 否则扇区定位与擦除范围都会算错。 */
#define STM32_FLASH_BANK_SIZE   (1024U * 1024U)
#define STM32_FLASH_SECTOR_SIZE (128U * 1024U)
#define STM32_FLASH_WORD_SIZE   32U

/* 双 Bank 器件取 FLASH_BANK_2 作为“第二 Bank”标识；单 Bank 器件退回
 * FLASH_BANK_1，此时 locate() 永远不会产生 Bank2 结果。 */
#ifdef FLASH_BANK_2
#define STM32_FLASH_LAST_BANK   FLASH_BANK_2
#else
#define STM32_FLASH_LAST_BANK   FLASH_BANK_1
#endif

/* 扇区定位结果：bank 为 FLASH_BANK_x 编码，sector 为 Bank 内 0 基扇区号。 */
typedef struct {
    uint32_t bank;
    uint32_t sector;
} stm32_flash_loc_t;

/* 把绝对地址换算成 (Bank, 扇区号)。
 * 以 FLASH_BASE 为原点，先按 1MB 划分 Bank，再在 Bank 内按 128KB 划分扇区。
 * 传入地址应已由调用方做过范围校验，否则会得到越界但“看起来合法”的值。 */
static stm32_flash_loc_t stm32_flash_locate(uintptr_t address)
{
    stm32_flash_loc_t loc;
    uintptr_t offset = address - (uintptr_t)FLASH_BASE;

    loc.bank = (offset >= STM32_FLASH_BANK_SIZE) ? STM32_FLASH_LAST_BANK
                                                 : FLASH_BANK_1;
    loc.sector = (uint32_t)((offset % STM32_FLASH_BANK_SIZE) /
                            STM32_FLASH_SECTOR_SIZE);
    return loc;
}

/* 由 (Bank, 扇区号) 反算扇区起始地址，用于校验擦除起点是否扇区对齐。 */
static uintptr_t stm32_flash_sector_start(uint32_t bank, uint32_t sector)
{
    uintptr_t base = (uintptr_t)FLASH_BASE;

    if (bank == STM32_FLASH_LAST_BANK) {
        base += STM32_FLASH_BANK_SIZE;
    }
    return base + (uintptr_t)sector * STM32_FLASH_SECTOR_SIZE;
}

/* 初始化 Flash 句柄：填充起始地址、容量、擦除粒度与编程粒度信息。
 * 只做描述性初始化，不打开编程/擦除权限（每次写擦自行 Unlock/Lock）。
 * erase_size 为 128KB 扇区、program_size 为 32 字节 FlashWord，调用方的
 * 分区表必须按这两个粒度对齐。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_ALREADY_INIT。 */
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
    handle->info.erase_size = STM32_FLASH_SECTOR_SIZE;
    handle->info.program_size = STM32_FLASH_WORD_SIZE;
    handle->info.flags = HAL_FLASH_FLAG_READ | HAL_FLASH_FLAG_WRITE |
                         HAL_FLASH_FLAG_ERASE;

    handle->base.state = HAL_STATE_READY;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 释放句柄（无硬件资源可释放，仅把状态置回 RESET）。
 * 注意不会补做 Lock：若上次写擦异常退出，Flash 可能仍处于解锁状态，
 * 安全敏感场景应在 deinit 前显式调用 hal_flash_lock()。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_flash_deinit(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    handle->base.state = HAL_STATE_RESET;
    handle->base.error = HAL_OK;
    return HAL_OK;
}

/* 取回句柄中缓存的 Flash 几何信息（起始地址/容量/擦写粒度/能力位）。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY。 */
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

/* 读取 Flash 内容：H7 的 Flash 在地址空间内直接映射，用 memcpy 即可，
 * 无需解锁或等待，执行期间不会阻塞取指（同 Bank 读会和取指争用总线）。
 * 约束：先做边界检查，防止从非法地址读触发 HardFault；length 为 0 视为成功。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY。 */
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

/* 向 Flash 写入数据，按 32 字节 FlashWord 为单位逐块编程。
 * 约束：目标地址必须按 FlashWord（32 字节）对齐，否则直接拒绝；长度不要求
 * 对齐，末块不足 32 字节时用 0xFF 补齐（Flash 擦除态，不会额外写坏数据）。
 * 时序：编程期间 Flash 总线被占用，同 Bank 取指会停顿，因此不能在中断里
 * 长时间写 Flash；双 Bank 器件可把代码放另一 Bank 规避。
 * 每次调用先解锁、结束时无论成败都重新上锁，避免权限长时间开放。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR（解锁失败）/
 *      HAL_IO_ERROR（编程失败，已停止后续块写入）。 */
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
    if ((address % STM32_FLASH_WORD_SIZE) != 0U) {
        return HAL_INVALID_PARAM;
    }

    if (HAL_FLASH_Unlock() != HAL_OK) {
        return HAL_ERROR;
    }

    for (offset = 0U; offset < length; offset += STM32_FLASH_WORD_SIZE) {
        uint32_t word[STM32_FLASH_WORD_SIZE / 4U] __attribute__((aligned(8)));
        size_t chunk = HAL_MIN((size_t)STM32_FLASH_WORD_SIZE, length - offset);

        memset(word, 0xFF, sizeof(word));
        memcpy(word, source + offset, chunk);
        if (HAL_FLASH_Program(FLASH_TYPEPROGRAM_FLASHWORD,
                              address + offset,
                              (uint32_t)(uintptr_t)word) != HAL_OK) {
            result = HAL_IO_ERROR;
            break;
        }
    }

    (void)HAL_FLASH_Lock();
    return result;
}

/* 按扇区擦除 [address, address+length) 覆盖的范围。
 * 约束：起始地址必须正好落在扇区边界，否则返回 HAL_INVALID_PARAM——H7 的
 * 扇区擦除不能部分擦除，允许非对齐会误擦相邻数据。
 * 跨 Bank 时按 Bank 逐个下发擦除请求（每 Bank 扇区号独立编号），
 * 单 Bank 内一次请求覆盖连续扇区以减少擦除次数。
 * VoltageRange 固定为 RANGE_3（2.7~3.6V），供电低于 2.7V 时编程/擦除会失败。
 * 擦除是毫秒级操作，期间该 Bank 取指停顿，且不得被中断打断配置流程。
 * 返回 HAL_OK / HAL_INVALID_PARAM / HAL_NOT_READY / HAL_ERROR（解锁失败）/
 *      HAL_IO_ERROR（擦除失败，已重新上锁）。 */
int hal_flash_erase(hal_flash_t *handle, uintptr_t address,
                    size_t length)
{
    FLASH_EraseInitTypeDef erase;
    uint32_t page_error = 0U;
    uintptr_t end;
    stm32_flash_loc_t first;
    stm32_flash_loc_t last;
    uint32_t bank;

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

    first = stm32_flash_locate(address);
    last = stm32_flash_locate(address + length - 1U);
    if (address != stm32_flash_sector_start(first.bank, first.sector)) {
        return HAL_INVALID_PARAM;
    }

    if (HAL_FLASH_Unlock() != HAL_OK) {
        return HAL_ERROR;
    }

    /* 跨 Bank 时分别擦除两个 Bank 的扇区范围。 */
    for (bank = first.bank; ; bank++) {
        uint32_t first_sector = (bank == first.bank) ? first.sector : 0U;
        uint32_t last_sector = (bank == last.bank) ?
                               last.sector : 7U;

        memset(&erase, 0, sizeof(erase));
        erase.TypeErase = FLASH_TYPEERASE_SECTORS;
        erase.Banks = bank;
        erase.Sector = first_sector;
        erase.NbSectors = last_sector - first_sector + 1U;
        erase.VoltageRange = FLASH_VOLTAGE_RANGE_3;

        if (HAL_FLASHEx_Erase(&erase, &page_error) != HAL_OK) {
            (void)HAL_FLASH_Lock();
            return HAL_IO_ERROR;
        }
        if (bank == last.bank) {
            break;
        }
    }

    (void)HAL_FLASH_Lock();
    return HAL_OK;
}

/* 显式上锁控制寄存器，撤销编程/擦除权限；失败被忽略（上锁无失败路径）。
 * 返回 HAL_OK / HAL_INVALID_PARAM。 */
int hal_flash_lock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    (void)HAL_FLASH_Lock();
    return HAL_OK;
}

/* 解锁 Flash 控制寄存器；H7 需要连续写入两个密钥序列，任一错误会锁定
 * 直到下次复位。供需要自行控制解锁时长的调用方使用。
 * 返回 HAL_OK / HAL_INVALID_PARAM / ros_cube_status() 映射码。 */
int hal_flash_unlock(hal_flash_t *handle)
{
    if (handle == NULL) {
        return HAL_INVALID_PARAM;
    }
    return ros_cube_status(HAL_FLASH_Unlock());
}

#endif /* ROS_STM32_H7 */
