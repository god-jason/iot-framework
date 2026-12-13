/*
 * fkv.c - 实例生命周期：初始化、格式化、挂载、统计、校验
 * ============================================================================
 *
 * 挂载流程（对应 config.c 的“扫描全部区取最新”）：
 *   1) 逐个读取各分区 SUPER 并校验 CRC；
 *   2) 取代次最大的已提交分区；
 *   3) 扫描该分区日志，恢复可追加偏移与最大序号。
 *
 * 只有在压缩完成、SUPER 最后写入之后，分区才被视为已提交，
 * 因此掉电不会把“拷贝到一半”的分区误认为有效数据。
 */

#include "fkv_internal.h"

/* 编译期确认落盘结构尺寸 */
typedef char fkv_super_size_check[(sizeof(fkv_super_t) == FKV_SUPER_SIZE) ? 1 : -1];
typedef char fkv_hdr_size_check[(sizeof(fkv_rec_hdr_t) == FKV_REC_HDR_SIZE) ? 1 : -1];

/* ============================== 分区 SUPER ============================== */

int fkv_super_read(fkv_t *fs, uint32_t index, fkv_super_t *sb)
{
    uint32_t crc;
    int rc;

    if (sb == NULL) {
        return FKV_ERR_PARAM;
    }
    rc = fkv_dev_read(fs, fkv_region_addr(fs, index), sb, FKV_SUPER_SIZE);
    if (rc != FKV_OK) {
        return rc;
    }
    if (sb->magic != FKV_SUPER_MAGIC) {
        return FKV_ERR_FORMAT;
    }
    if (sb->version != FKV_VERSION) {
        return FKV_ERR_VERSION;
    }
    if (sb->hdr_size != FKV_SUPER_SIZE ||
        sb->data_start != FKV_SUPER_SIZE || sb->generation == 0U) {
        return FKV_ERR_FORMAT;
    }
    crc = crc32(sb, FKV_SUPER_SIZE - 4U);
    if (crc != sb->crc32) {
        return FKV_ERR_FORMAT;
    }
    return FKV_OK;
}

int fkv_super_write(fkv_t *fs, uint32_t index, const fkv_super_t *sb)
{
    fkv_super_t tmp = *sb;
    fkv_super_t check;
    uint32_t addr = fkv_region_addr(fs, index);
    int rc;

    tmp.magic = FKV_SUPER_MAGIC;
    tmp.version = FKV_VERSION;
    tmp.hdr_size = FKV_SUPER_SIZE;
    tmp.data_start = FKV_SUPER_SIZE;
    tmp.crc32 = crc32(&tmp, FKV_SUPER_SIZE - 4U);

    rc = fkv_dev_program(fs, addr, &tmp, FKV_SUPER_SIZE);
    if (rc != FKV_OK) {
        return rc;
    }
    rc = fkv_dev_read(fs, addr, &check, FKV_SUPER_SIZE);
    if (rc != FKV_OK) {
        return rc;
    }
    return (memcmp(&check, &tmp, FKV_SUPER_SIZE) == 0) ? FKV_OK : FKV_ERR_IO;
}

/* ============================== 日志遍历 ============================== */

int fkv_walk(fkv_t *fs, uint32_t index, uint8_t verify_crc,
             fkv_scan_cb_t cb, void *ctx,
             uint32_t *write_off, uint32_t *count, uint32_t *max_seq)
{
    uint32_t base = fkv_region_addr(fs, index);
    uint32_t off = FKV_SUPER_SIZE;
    uint32_t n = 0U;
    uint32_t seq = 0U;
    uint8_t broken = 0U;
    int rc;

    while (off + FKV_REC_HDR_SIZE + FKV_COMMIT_SIZE <= fs->region_size) {
        fkv_rec_hdr_t hdr;
        uint32_t total;

        rc = fkv_dev_read(fs, base + off, &hdr, FKV_REC_HDR_SIZE);
        if (rc != FKV_OK) {
            return rc;
        }
        if (hdr.magic == FKV_ERASED_U32) {
            break;                      /* 空尾 */
        }
        if (!fkv_hdr_sane(fs, &hdr)) {
            broken = 1U;
            break;
        }
        total = fkv_rec_size(fs, hdr.key_len, hdr.payload_len);
        if (off + total > fs->region_size) {
            broken = 1U;
            break;
        }
        rc = fkv_rec_committed(fs, base + off, &hdr);
        if (rc != FKV_OK) {
            broken = 1U;                /* 未提交的半成品：到此为止 */
            break;
        }
        if (verify_crc != 0U) {
            rc = fkv_rec_valid(fs, base + off, &hdr);
            if (rc != FKV_OK) {
                return FKV_ERR_CORRUPT;
            }
        }
        n++;
        if (hdr.sequence > seq) {
            seq = hdr.sequence;
        }
        if (cb != NULL) {
            rc = cb(fs, &hdr, base + off, ctx);
            if (rc != FKV_OK) {
                return rc;
            }
        }
        off += total;
    }

    if (write_off != NULL) {
        *write_off = (broken != 0U) ? fs->region_size : off;
    }
    if (count != NULL) {
        *count = n;
    }
    if (max_seq != NULL) {
        *max_seq = seq;
    }
    return FKV_OK;
}

/* ============================== 初始化 ============================== */

int fkv_init(fkv_t *fs, const fkv_blockdev_t *dev, const fkv_config_t *cfg)
{
    uint32_t region;
    uint32_t max_value;
    uint32_t count;
    uint32_t i;

    if (fs == NULL || dev == NULL || cfg == NULL ||
        dev->read == NULL || dev->program == NULL || dev->erase == NULL) {
        return FKV_ERR_PARAM;
    }
    if (dev->erase_size == 0U) {
        return FKV_ERR_PARAM;
    }

    count = cfg->region_count;
    if (count < 2U) {
        count = 2U;                     /* 0/1 回落到默认双区 */
    } else if (count > FKV_MAX_REGIONS) {
        count = FKV_MAX_REGIONS;
    }
    if (dev->total_size < count * dev->erase_size) {
        return FKV_ERR_PARAM;
    }

    max_value = cfg->max_value;
    if (max_value == 0U || max_value > FKV_VALUE_MAX) {
        max_value = FKV_VALUE_MAX;
    }
    if (cfg->workbuf == NULL || cfg->workbuf_size < max_value) {
        return FKV_ERR_PARAM;
    }

    memset(fs, 0, sizeof(*fs));
    fs->dev = *dev;
    fs->cfg = *cfg;
    fs->workbuf = cfg->workbuf;
    fs->workbuf_size = cfg->workbuf_size;
    fs->max_value = max_value;
    fs->readonly = (cfg->readonly != 0U) ? 1U : 0U;

    /* 分区数等分介质；容量按擦除单元向下取整 */
    region = (dev->total_size / count / dev->erase_size) * dev->erase_size;
    if (region < FKV_MIN_REGION_SIZE) {
        return FKV_ERR_PARAM;
    }
    fs->region_count = (uint8_t)count;
    fs->region_size = region;
    for (i = 0U; i < count; i++) {
        fs->region_base[i] = dev->start_addr + i * region;
    }

    fs->mounted = 0U;
    return FKV_OK;
}

/* ============================== 格式化 ============================== */

int fkv_format(fkv_t *fs)
{
    fkv_super_t sb;
    uint32_t i;
    int rc;

    if (fs == NULL || fs->dev.read == NULL || fs->region_count < 2U) {
        return FKV_ERR_PARAM;
    }
    if (fs->readonly != 0U) {
        return FKV_ERR_READONLY;
    }

    fs->mounted = 0U;

    for (i = 0U; i < (uint32_t)fs->region_count; i++) {
        rc = fkv_dev_erase(fs, fs->region_base[i], fs->region_size);
        if (rc != FKV_OK) {
            return rc;
        }
    }

    memset(&sb, 0, sizeof(sb));
    sb.generation = 1U;
    sb.record_count = 0U;
    sb.live_bytes = 0U;
    rc = fkv_super_write(fs, 0U, &sb);
    if (rc != FKV_OK) {
        return rc;
    }

    fs->active = 0U;
    fs->write_off = FKV_SUPER_SIZE;
    fs->generation = 1U;
    fs->seq = 1U;
    fs->record_count = 0U;
    fs->mounted = 1U;
    return FKV_OK;
}

/* ============================== 挂载 ============================== */

int fkv_mount(fkv_t *fs)
{
    fkv_super_t sb[FKV_MAX_REGIONS];
    int rc[FKV_MAX_REGIONS];
    uint32_t pick = 0U;
    uint8_t found = 0U;
    uint32_t write_off = 0U;
    uint32_t count = 0U;
    uint32_t max_seq = 0U;
    uint32_t i;
    int wrc;

    if (fs == NULL || fs->dev.read == NULL) {
        return FKV_ERR_PARAM;
    }

    fs->mounted = 0U;

    for (i = 0U; i < (uint32_t)fs->region_count; i++) {
        rc[i] = fkv_super_read(fs, i, &sb[i]);
        if (rc[i] != FKV_OK) {
            continue;
        }
        if (found == 0U ||
            (int32_t)(sb[i].generation - sb[pick].generation) > 0) {
            pick = i;
            found = 1U;
        }
    }
    if (found == 0U) {
        for (i = 0U; i < (uint32_t)fs->region_count; i++) {
            if (rc[i] == FKV_ERR_VERSION) {
                return FKV_ERR_VERSION;
            }
        }
        return FKV_ERR_FORMAT;
    }

    fs->active = (uint8_t)pick;
    fs->generation = sb[pick].generation;
    fs->write_off = FKV_SUPER_SIZE;

    wrc = fkv_walk(fs, pick, 0U, NULL, NULL, &write_off, &count, &max_seq);
    if (wrc != FKV_OK) {
        return wrc;
    }

    fs->write_off = write_off;
    fs->record_count = count;
    fs->seq = (max_seq == 0xFFFFFFFFU) ? 1U : (max_seq + 1U);
    fs->mounted = 1U;
    return FKV_OK;
}

int fkv_unmount(fkv_t *fs)
{
    if (fs == NULL) {
        return FKV_ERR_PARAM;
    }
    fs->mounted = 0U;
    return FKV_OK;
}

int fkv_sync(fkv_t *fs)
{
    if (fs == NULL || !fs->mounted) {
        return FKV_ERR_STATE;
    }
    if (fs->dev.sync == NULL) {
        return FKV_OK;
    }
    return (fs->dev.sync(fs->dev.ctx) == 0) ? FKV_OK : FKV_ERR_IO;
}

/* ============================== 统计与校验 ============================== */

int fkv_statfs(fkv_t *fs, fkv_statfs_t *stat)
{
    uint32_t total;
    uint32_t used;

    if (fs == NULL || stat == NULL || !fs->mounted) {
        return FKV_ERR_STATE;
    }

    total = fs->region_size - FKV_SUPER_SIZE;
    used = (fs->write_off > FKV_SUPER_SIZE) ? (fs->write_off - FKV_SUPER_SIZE)
                                            : 0U;
    if (used > total) {
        used = total;
    }

    stat->total_bytes = total;
    stat->used_bytes = used;
    stat->free_bytes = total - used;
    stat->total_blocks = (uint32_t)fs->region_count;
    stat->used_blocks = 1U;
    stat->block_size = fs->region_size;
    return FKV_OK;
}

int fkv_check(fkv_t *fs)
{
    uint32_t write_off = 0U;
    uint32_t count = 0U;
    uint32_t max_seq = 0U;
    int rc;

    if (fs == NULL || !fs->mounted) {
        return FKV_ERR_STATE;
    }

    rc = fkv_walk(fs, fs->active, 1U, NULL, NULL, &write_off, &count, &max_seq);
    return rc;
}

int fkv_gc(fkv_t *fs)
{
    int rc;

    if (fs == NULL || !fs->mounted) {
        return FKV_ERR_STATE;
    }
    if (fs->readonly != 0U) {
        return FKV_ERR_READONLY;
    }

    rc = fkv_compact(fs);
    return rc;
}

/* ============================== 错误信息 ============================== */

const char *fkv_strerror(int error)
{
    switch (error) {
    case FKV_OK:            return "ok";
    case FKV_ERR_PARAM:     return "invalid parameter";
    case FKV_ERR_IO:        return "io error";
    case FKV_ERR_CRC:       return "crc error";
    case FKV_ERR_FORMAT:    return "not formatted";
    case FKV_ERR_VERSION:   return "version mismatch";
    case FKV_ERR_NOENT:     return "key not found";
    case FKV_ERR_NOSPC:     return "no space";
    case FKV_ERR_NOMEM:     return "buffer too small";
    case FKV_ERR_INVAL:     return "invalid value";
    case FKV_ERR_READONLY:  return "read only";
    case FKV_ERR_CORRUPT:   return "corrupted";
    case FKV_ERR_STATE:     return "bad state";
    default:                return "unknown error";
    }
}
