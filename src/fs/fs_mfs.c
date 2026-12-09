/*
 * fs_mfs.c - SPI Flash 上的 MFS 文件系统后端
 *
 * 硬件：
 *   SPI1_SCK  = PB3  (AF5)
 *   SPI1_MISO = PB4  (AF5)
 *   SPI1_MOSI = PB5  (AF5)
 *   CS        = PA15
 *
 * MFS 适配为 fs_ops_t 并挂载到 VFS 根目录 "/"；锁由 MFS 的 lock/unlock
 * 统一持有，适配层不重复加锁。
 */

#include "fs_mfs.h"

#if defined(FS_ENABLE) && defined(ROS_STM32_F4)

#include "fs.h"
#include "hal_spi.h"
#include "log.h"
#include "mfs.h"
#include "ros.h"
#include "w25qxx/w25qxx.h"

#include "stm32_cube.h"

#include <stdio.h>
#include <string.h>

static hal_spi_t       s_spi;
static w25qxx_handle_t s_flash;
static ros_mutex_t     s_lock;
static uint8_t         s_ready;

/* ============================== MFS 适配层 ============================== */

typedef struct {
    mfs_t fs;
    mfs_blockdev_t dev;
    mfs_config_t cfg;
    uint8_t workbuf[MFS_WORKBUF_SIZE];
    char mount[FS_MOUNT_MAX];
    uint32_t sector_size;
    uint8_t mounted;
    uint8_t auto_format;
} fs_mfs_t;

static fs_mfs_t s_mfs;

static int mfs_op_format(void *ctx)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    int err = mfs_format(&m->fs);

    if (err == MFS_OK) {
        m->mounted = 1u;
    }
    return (err);
}

static int mfs_op_mount(void *ctx)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    int err = mfs_mount(&m->fs);

    if (err != MFS_OK && m->auto_format != 0u) {
        err = mfs_format(&m->fs);
    }
    if (err == MFS_OK) {
        m->mounted = 1u;
    }
    return (err);
}

static int mfs_op_unmount(void *ctx)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    int err = mfs_unmount(&m->fs);

    m->mounted = 0u;
    return (err);
}

static int mfs_op_statfs(void *ctx, fs_statfs_t *stat)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    mfs_statfs_t st;
    int err;

    if (stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_statfs(&m->fs, &st);
    if (err != MFS_OK) {
        return (err);
    }
    stat->total_bytes = st.total_bytes;
    stat->used_bytes = st.used_bytes;
    stat->free_bytes = st.free_bytes;
    stat->total_blocks = st.total_blocks;
    stat->used_blocks = (st.total_blocks >= st.free_blocks + st.bad_blocks)
                            ? st.total_blocks - st.free_blocks - st.bad_blocks
                            : 0u;
    stat->block_size = st.block_size;
    return FS_OK;
}

static int mfs_op_open(void *ctx, const char *path, uint32_t flags, void **fp)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    mfs_file_t *file = NULL;
    int err;

    if (path == NULL || fp == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_open(&m->fs, path, flags, &file);
    if (err != MFS_OK) {
        return (err);
    }
    *fp = file;
    return FS_OK;
}

static int mfs_op_close(void *ctx, void *fp)
{
    (void)ctx;
    return (mfs_close((mfs_file_t *)fp));
}

static int32_t mfs_op_read(void *ctx, void *fp, void *buf, uint32_t size)
{
    (void)ctx;
    return (mfs_read((mfs_file_t *)fp, buf, size));
}

static int32_t mfs_op_write(void *ctx, void *fp, const void *buf,
                            uint32_t size)
{
    (void)ctx;
    return (mfs_write((mfs_file_t *)fp, buf, size));
}

static int mfs_op_seek(void *ctx, void *fp, int32_t offset, int whence)
{
    (void)ctx;
    return (mfs_seek((mfs_file_t *)fp, offset, whence));
}

static int32_t mfs_op_tell(void *ctx, void *fp)
{
    (void)ctx;
    return (int32_t)mfs_tell((mfs_file_t *)fp);
}

static uint32_t mfs_op_size(void *ctx, void *fp)
{
    (void)ctx;
    return (uint32_t)mfs_size((mfs_file_t *)fp);
}

static int mfs_op_stat(void *ctx, const char *path, fs_stat_t *stat)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    mfs_stat_t st;
    int err;

    if (path == NULL || stat == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_stat(&m->fs, path, &st);
    if (err != MFS_OK) {
        return (err);
    }
    stat->type = st.type;
    stat->size = st.size;
    (void)snprintf(stat->name, sizeof(stat->name), "%s", st.name);
    return FS_OK;
}

static int mfs_op_mkdir(void *ctx, const char *path)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;

    return (mfs_mkdir(&m->fs, path));
}

static int mfs_op_rmdir(void *ctx, const char *path)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;

    return (mfs_rmdir(&m->fs, path));
}

static int mfs_op_unlink(void *ctx, const char *path)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;

    return (mfs_unlink(&m->fs, path));
}

static int mfs_op_rename(void *ctx, const char *oldpath, const char *newpath)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;

    return (mfs_rename(&m->fs, oldpath, newpath));
}

static int mfs_op_opendir(void *ctx, const char *path, void **dp)
{
    fs_mfs_t *m = (fs_mfs_t *)ctx;
    mfs_dir_t *dir = NULL;
    int err;

    if (path == NULL || dp == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_opendir(&m->fs, path, &dir);
    if (err != MFS_OK) {
        return (err);
    }
    *dp = dir;
    return FS_OK;
}

static int mfs_op_readdir(void *ctx, void *dp, fs_dirent_t *entry)
{
    (void)ctx;
    mfs_dirent_t ent;
    int err;

    if (entry == NULL) {
        return FS_ERR_INVAL;
    }
    err = mfs_readdir((mfs_dir_t *)dp, &ent);
    if (err < 0) {
        return (err);
    }
    if (err > 0) {
        return 1;                        /* 遍历结束 */
    }
    entry->type = ent.type;
    entry->size = ent.size;
    (void)snprintf(entry->name, sizeof(entry->name), "%s", ent.name);
    return 0;
}

static int mfs_op_closedir(void *ctx, void *dp)
{
    (void)ctx;
    return (mfs_closedir((mfs_dir_t *)dp));
}

static const fs_ops_t s_mfs_ops = {
    .format = mfs_op_format,
    .mount = mfs_op_mount,
    .unmount = mfs_op_unmount,
    .statfs = mfs_op_statfs,
    .open = mfs_op_open,
    .close = mfs_op_close,
    .read = mfs_op_read,
    .write = mfs_op_write,
    .seek = mfs_op_seek,
    .tell = mfs_op_tell,
    .size = mfs_op_size,
    .stat = mfs_op_stat,
    .mkdir = mfs_op_mkdir,
    .rmdir = mfs_op_rmdir,
    .unlink = mfs_op_unlink,
    .rename = mfs_op_rename,
    .opendir = mfs_op_opendir,
    .readdir = mfs_op_readdir,
    .closedir = mfs_op_closedir
};

/* ============================== 硬件与块设备 ============================== */

/*
 * Cube SPI 初始化钩子：SPI1 复用 PB3(SCK)/PB4(MISO)/PB5(MOSI)。
 * 使用 weak，允许板级/应用提供同名强符号覆盖。
 */
__attribute__((weak)) void HAL_SPI_MspInit(SPI_HandleTypeDef *hspi)
{
    GPIO_InitTypeDef gpio;

    if (hspi->Instance == SPI1) {
        __HAL_RCC_SPI1_CLK_ENABLE();
        __HAL_RCC_GPIOB_CLK_ENABLE();

        memset(&gpio, 0, sizeof(gpio));
        gpio.Pin = GPIO_PIN_3 | GPIO_PIN_4 | GPIO_PIN_5;
        gpio.Mode = GPIO_MODE_AF_PP;
        gpio.Pull = GPIO_NOPULL;
        gpio.Speed = GPIO_SPEED_FREQ_VERY_HIGH;
        gpio.Alternate = GPIO_AF5_SPI1;
        HAL_GPIO_Init(GPIOB, &gpio);
    }
}

/* 块设备回调：锁由 MFS 的 lock/unlock 统一持有 */
static int mfs_flash_read(void *ctx, uint32_t addr, void *buffer, uint32_t size)
{
    (void)ctx;
    if (w25qxx_read(&s_flash, addr, buffer, (size_t)size) != HAL_OK) {
        return -1;
    }
    return 0;
}

static int mfs_flash_program(void *ctx, uint32_t addr,
                             const void *buffer, uint32_t size)
{
    (void)ctx;
    if (w25qxx_write(&s_flash, addr, buffer, (size_t)size) != HAL_OK) {
        return -1;
    }
    return 0;
}

/* MFS 以块为单位擦除，这里按 4KB 扇区循环调用 W25Q 驱动 */
static int mfs_flash_erase(void *ctx, uint32_t addr, uint32_t size)
{
    uint32_t off;

    (void)ctx;
    for (off = 0u; off < size; off += s_mfs.sector_size) {
        if (w25qxx_erase_sector(&s_flash, addr + off) != HAL_OK) {
            return -1;
        }
    }
    return 0;
}

static int mfs_flash_sync(void *ctx)
{
    (void)ctx;
    return 0;                           /* W25Q 写入为同步等待完成 */
}

static void mfs_lock(void *ctx)
{
    (void)ctx;
    (void)ros_mutex_lock(&s_lock, ROS_TIMEOUT_FOREVER);
}

static void mfs_unlock(void *ctx)
{
    (void)ctx;
    (void)ros_mutex_unlock(&s_lock);
}

/* ============================== 对外接口 ============================== */

int fs_mfs_init(const fs_mfs_cfg_t *cfg)
{
    hal_spi_config_t spi_cfg;
    fs_statfs_t stat;
    const char *mount;
    uint32_t part_size;
    uint32_t part_limit;
    uint32_t sector;
    uint32_t baud;
    uint32_t cs_pin;
    uint8_t spi_id;
    size_t mlen;
    int rc;

    if (s_ready != 0U) {
        return 0;
    }

    mount = (cfg != NULL && cfg->mount != NULL && cfg->mount[0] != '\0')
                ? cfg->mount : FS_MFS_DEFAULT_MOUNT;
    spi_id = (cfg != NULL) ? cfg->spi_id : FS_MFS_DEFAULT_SPI_ID;
    cs_pin = (cfg != NULL && cfg->cs_pin != 0U)
                 ? cfg->cs_pin : FS_MFS_DEFAULT_CS_PIN;
    baud = (cfg != NULL && cfg->baudrate != 0U)
               ? cfg->baudrate : FS_MFS_DEFAULT_BAUD;
    part_limit = (cfg != NULL && cfg->partition_size != 0U)
                     ? cfg->partition_size : FS_MFS_DEFAULT_PARTITION;
    sector = (cfg != NULL && cfg->sector_size != 0U)
                 ? cfg->sector_size : FS_MFS_DEFAULT_SECTOR;
    mlen = strlen(mount);
    if (mlen == 0U || mlen >= FS_MOUNT_MAX) {
        return -1;
    }

    (void)ros_mutex_init(&s_lock);

    memset(&spi_cfg, 0, sizeof(spi_cfg));
    spi_cfg.id = spi_id;
    spi_cfg.mode = HAL_SPI_MODE_MASTER;
    spi_cfg.direction = HAL_SPI_DIRECTION_2LINES;
    spi_cfg.baudrate = baud;
    spi_cfg.cpol = HAL_SPI_CPOL_LOW;
    spi_cfg.cpha = HAL_SPI_CPHA_1EDGE;
    spi_cfg.bit_order = HAL_SPI_BITORDER_MSB;
    spi_cfg.data_bits = 8U;
    rc = hal_spi_init(&s_spi, &spi_cfg);
    if (rc != HAL_OK) {
        LOG_ERROR("fs", "spi init failed: %d", rc);
        return -1;
    }

    rc = w25qxx_init(&s_flash, &s_spi, (uint16_t)cs_pin);
    if (rc != HAL_OK) {
        LOG_ERROR("fs", "spi flash init failed: %d", rc);
        return -1;
    }

    /* 分区取容量与配置值的较小者，并按扇区向下对齐 */
    part_size = s_flash.capacity;
    if (part_size > part_limit) {
        part_size = part_limit;
    }
    part_size = (part_size / sector) * sector;
    if (part_size < 3u * sector) {
        LOG_ERROR("fs", "spi flash capacity invalid");
        return -1;
    }

    memset(&s_mfs, 0, sizeof(s_mfs));
    memcpy(s_mfs.mount, mount, mlen + 1U);
    s_mfs.sector_size = sector;
    s_mfs.auto_format = 1u;

    s_mfs.dev.read = mfs_flash_read;
    s_mfs.dev.program = mfs_flash_program;
    s_mfs.dev.erase = mfs_flash_erase;
    s_mfs.dev.sync = mfs_flash_sync;
    s_mfs.dev.start_addr = 0u;
    s_mfs.dev.total_size = part_size;
    s_mfs.dev.erase_size = sector;
    s_mfs.dev.program_size = 1u;
    s_mfs.dev.read_size = 1u;

    s_mfs.cfg.workbuf = s_mfs.workbuf;
    s_mfs.cfg.workbuf_size = sizeof(s_mfs.workbuf);
    s_mfs.cfg.max_open_files = MFS_MAX_OPEN_FILES;
    s_mfs.cfg.max_open_dirs = MFS_MAX_OPEN_DIRS;
    s_mfs.cfg.auto_gc = 1u;
    s_mfs.cfg.lock = mfs_lock;
    s_mfs.cfg.unlock = mfs_unlock;

    rc = (mfs_init(&s_mfs.fs, &s_mfs.dev, &s_mfs.cfg));
    if (rc != FS_OK) {
        LOG_ERROR("fs", "mfs init failed: %d", rc);
        return -1;
    }

    rc = fs_mount(s_mfs.mount, &s_mfs_ops, &s_mfs);
    if (rc != FS_OK) {
        LOG_ERROR("fs", "mount '%s' failed: %d", s_mfs.mount, rc);
        return -1;
    }

    if (fs_statfs(s_mfs.mount, &stat) == FS_OK) {
        LOG_INFO("fs", "%s mounted: %u KB free / %u KB", s_mfs.mount,
              (unsigned)(stat.free_bytes / 1024U),
              (unsigned)(stat.total_bytes / 1024U));
    } else {
        LOG_INFO("fs", "%s mounted", s_mfs.mount);
    }

    s_ready = 1u;
    return 0;
}

int fs_mfs_ready(void)
{
    return (s_ready != 0u) ? 0 : -1;
}

#endif /* FS_ENABLE && ROS_STM32_F4 */
