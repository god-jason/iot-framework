/*
 * app_config.c - PC Shell 配置持久化（RAM 模拟 Flash）
 *
 * PC 端没有内部 Flash，这里用一段静态 RAM 模拟 fkv 的双区介质：
 *   read    ：直接拷贝；
 *   program ：模拟 NOR 只能 1 -> 0；
 *   erase   ：填充 0xFF。
 * 进程退出后内容丢失，仅用于演示 Modbus 参数读写流程。
 */

#include "app_config.h"

#include "config.h"
#include "fkv.h"
#include "log.h"

#include <string.h>

/* ---------------- RAM 模拟 Flash ---------------- */

#define CFG_FLASH_SECTOR    4096U
#define CFG_FLASH_SIZE      (CFG_FLASH_SECTOR * 2U)
#define CFG_KV_MAX_VALUE    192U

static uint8_t s_flash[CFG_FLASH_SIZE];
static uint8_t s_work[CFG_KV_MAX_VALUE];
static fkv_t s_kv;

static int flash_read(void *ctx, uint32_t addr, void *buf, uint32_t size)
{
    (void)ctx;
    if (addr > CFG_FLASH_SIZE || size > CFG_FLASH_SIZE - addr) {
        return -1;
    }
    memcpy(buf, &s_flash[addr], size);
    return 0;
}

static int flash_program(void *ctx, uint32_t addr, const void *buf,
                         uint32_t size)
{
    const uint8_t *src = (const uint8_t *)buf;
    uint32_t i;

    (void)ctx;
    if (addr > CFG_FLASH_SIZE || size > CFG_FLASH_SIZE - addr) {
        return -1;
    }
    for (i = 0U; i < size; i++) {
        s_flash[addr + i] &= src[i];        /* 只能把 1 变成 0 */
    }
    return 0;
}

static int flash_erase(void *ctx, uint32_t addr, uint32_t size)
{
    (void)ctx;
    if (size != CFG_FLASH_SECTOR || (addr % CFG_FLASH_SECTOR) != 0U ||
        addr > CFG_FLASH_SIZE || size > CFG_FLASH_SIZE - addr) {
        return -1;
    }
    memset(&s_flash[addr], 0xFF, size);
    return 0;
}

static const fkv_blockdev_t s_dev = {
    .read = flash_read,
    .program = flash_program,
    .erase = flash_erase,
    .sync = NULL,
    .ctx = NULL,
    .start_addr = 0U,
    .total_size = CFG_FLASH_SIZE,
    .erase_size = CFG_FLASH_SECTOR,
    .program_size = 4U
};

static const fkv_config_t s_kv_cfg = {
    .workbuf = s_work,
    .workbuf_size = sizeof(s_work),
    .max_value = CFG_KV_MAX_VALUE,
    .readonly = 0U
};

/* 上电初始化并挂载 KV；擦除态时自动格式化 */
static int kv_open(void)
{
    int rc;

    memset(s_flash, 0xFF, sizeof(s_flash));
    rc = fkv_init(&s_kv, &s_dev, &s_kv_cfg);
    if (rc != FKV_OK) {
        return -1;
    }
    rc = fkv_mount(&s_kv);
    if (rc == FKV_ERR_FORMAT) {
        if (fkv_format(&s_kv) != FKV_OK) {
            return -1;
        }
        rc = FKV_OK;
    }
    return (rc == FKV_OK) ? 0 : -1;
}

/* ---------------- 配置实例 ---------------- */

static master_cfg_t s_master;
static modbus_cfg_t s_modbus;
static uint8_t s_ready;

/* 先清零（含对齐填充），再按字段表填默认值 */
static void master_defaults(void)
{
    memset(&s_master, 0, sizeof(s_master));
    STRUCT_DEFAULTS(master_cfg_t, &s_master);
}

static void modbus_defaults(void)
{
    memset(&s_modbus, 0, sizeof(s_modbus));
    STRUCT_DEFAULTS(modbus_cfg_t, &s_modbus);
}

static void master_log(void)
{
    LOG_I("cfg", "master %s:%u id=%s model=%s keepalive=%u",
          s_master.host, (unsigned)s_master.port, s_master.device_id,
          s_master.model_id, (unsigned)s_master.keepalive_s);
}

static void modbus_log(void)
{
    LOG_I("cfg", "modbus addr=%u baud=%lu parity=%u stop=%u",
          (unsigned)s_modbus.address, (unsigned long)s_modbus.baudrate,
          (unsigned)s_modbus.parity, (unsigned)s_modbus.stop_bits);
}

int app_config_init(void)
{
    int rc;
    uint8_t need_master = 0U;
    uint8_t need_modbus = 0U;

    if (kv_open() != 0) {
        LOG_E("cfg", "kv init failed");
        return -1;
    }

    (void)config_init(&s_kv, APP_CFG_VERSION, (uint32_t)sizeof(s_master));

    master_defaults();
    rc = config_load(APP_CFG_KEY_MASTER, &s_master, sizeof(s_master));
    if (rc == CONFIG_OK) {
        if (s_master.magic != MASTER_CFG_MAGIC) {
            LOG_W("cfg", "master magic 0x%lX mismatch, use defaults",
                  (unsigned long)s_master.magic);
            master_defaults();
            need_master = 1U;
        } else {
            master_log();
        }
    } else if (rc == CONFIG_NONE) {
        need_master = 1U;
    } else {
        LOG_W("cfg", "master load failed (%d), use defaults", rc);
        master_defaults();
        need_master = 1U;
    }

    modbus_defaults();
    rc = config_load(APP_CFG_KEY_MODBUS, &s_modbus, sizeof(s_modbus));
    if (rc == CONFIG_OK) {
        if (s_modbus.magic != MODBUS_CFG_MAGIC) {
            LOG_W("cfg", "modbus magic mismatch, use defaults");
            modbus_defaults();
            need_modbus = 1U;
        } else {
            modbus_log();
        }
    } else if (rc == CONFIG_NONE) {
        need_modbus = 1U;
    } else {
        LOG_W("cfg", "modbus load failed (%d), use defaults", rc);
        modbus_defaults();
        need_modbus = 1U;
    }

    s_ready = 1U;
    if (need_master != 0U) {
        (void)app_config_save_master();
    }
    if (need_modbus != 0U) {
        (void)app_config_save_modbus();
    }

    /* 注册为配置项：Modbus FC03/06/10 按 register_address + size 命中 */
    CFG_REGISTER(APP_CFG_KEY_MASTER, master_cfg_t, APP_CFG_REG_MASTER);
    CFG_REGISTER(APP_CFG_KEY_MODBUS, modbus_cfg_t, APP_CFG_REG_MODBUS);
    return 0;
}

int app_config_reload(void)
{
    int rc;

    if (s_ready == 0U) {
        return -1;
    }

    master_defaults();
    rc = config_load(APP_CFG_KEY_MASTER, &s_master, sizeof(s_master));
    if (rc != CONFIG_OK || s_master.magic != MASTER_CFG_MAGIC) {
        master_defaults();
    }

    modbus_defaults();
    rc = config_load(APP_CFG_KEY_MODBUS, &s_modbus, sizeof(s_modbus));
    if (rc != CONFIG_OK || s_modbus.magic != MODBUS_CFG_MAGIC) {
        modbus_defaults();
    }
    return 0;
}

const master_cfg_t *app_config_master(void)
{
    return &s_master;
}

const modbus_cfg_t *app_config_modbus(void)
{
    return &s_modbus;
}

master_cfg_t *app_config_master_mut(void)
{
    return &s_master;
}

modbus_cfg_t *app_config_modbus_mut(void)
{
    return &s_modbus;
}

int app_config_save_master(void)
{
    if (s_ready == 0U) {
        return -1;
    }
    s_master.magic = MASTER_CFG_MAGIC;
    if (config_save(APP_CFG_KEY_MASTER, &s_master,
                    sizeof(s_master)) != CONFIG_OK) {
        LOG_E("cfg", "master save failed");
        return -1;
    }
    return 0;
}

int app_config_save_modbus(void)
{
    if (s_ready == 0U) {
        return -1;
    }
    s_modbus.magic = MODBUS_CFG_MAGIC;
    if (config_save(APP_CFG_KEY_MODBUS, &s_modbus,
                    sizeof(s_modbus)) != CONFIG_OK) {
        LOG_E("cfg", "modbus save failed");
        return -1;
    }
    return 0;
}
