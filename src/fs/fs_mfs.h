#ifndef FS_MFS_H
#define FS_MFS_H

/*
 * fs_mfs.h - SPI Flash 上的 MFS 文件系统后端
 *
 * 使用 SPI + W25Qxx，把 MFS 分区挂载到指定 VFS 挂载点（默认 "/"）。
 * 未格式化时自动格式化；GPIO 复用由板级 HAL_SPI_MspInit 提供。
 */

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 默认参数 */
#ifndef FS_MFS_DEFAULT_SPI_ID
#define FS_MFS_DEFAULT_SPI_ID       0U              /* SPI1 */
#endif
#ifndef FS_MFS_DEFAULT_CS_PIN
#define FS_MFS_DEFAULT_CS_PIN       15U             /* HAL_PIN(0,15) = PA15 */
#endif
#ifndef FS_MFS_DEFAULT_BAUD
#define FS_MFS_DEFAULT_BAUD         10000000U       /* 10MHz */
#endif
#ifndef FS_MFS_DEFAULT_PARTITION
#define FS_MFS_DEFAULT_PARTITION    (2048U * 1024U) /* 2MB */
#endif
#ifndef FS_MFS_DEFAULT_SECTOR
#define FS_MFS_DEFAULT_SECTOR       4096U           /* W25Q 扇区 */
#endif
#ifndef FS_MFS_DEFAULT_MOUNT
#define FS_MFS_DEFAULT_MOUNT        "/"
#endif

typedef struct {
    const char *mount;          /* VFS 挂载点，NULL/空串使用 "/" */
    uint8_t     spi_id;         /* HAL SPI 编号，0=SPI1 */
    uint32_t    cs_pin;         /* 片选引脚（HAL_PIN 编码），0 使用默认 PA15 */
    uint32_t    baudrate;       /* SPI 频率，0 使用 10MHz */
    uint32_t    partition_size; /* MFS 分区大小，0 使用 2MB */
    uint32_t    sector_size;    /* 擦除扇区大小，0 使用 4096 */
} fs_mfs_cfg_t;

/*
 * 初始化 SPI Flash 并挂载 MFS；cfg 为 NULL 时使用全部默认参数。
 * 返回 0 成功，-1 失败。
 */
int fs_mfs_init(const fs_mfs_cfg_t *cfg);

/* 文件系统是否已就绪：0=就绪，-1=未挂载 */
int fs_mfs_ready(void);

#ifdef __cplusplus
}
#endif

#endif /* FS_MFS_H */
