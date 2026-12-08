/*
 * app_config.c - STM32F407VET6 配置持久化
 *
 * 存储后端已下沉到 src/config/config_fkv.c：
 *   应用只需初始化 boot_kv，再注册配置类型即可。
 */

#include "app_config.h"

#include "boot_kv.h"
#include "config.h"
#include "config_fkv.h"
#include "master_config.h"
#include "modbus_server_config.h"

int app_config_init(void)
{
    if (boot_kv_init() != 0) {
        return -1;
    }
    (void)config_fkv_init(boot_kv());

    /* 注册配置类型：寄存器地址在此直接指定 */
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);

    return 0;
}
