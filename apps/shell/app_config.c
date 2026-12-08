/*
 * app_config.c - PC Shell 配置持久化
 *
 * 存储后端已下沉到 src/config/config_vfs.c：
 *   应用只需绑定 VFS JSON 后端，再注册配置类型即可。
 */

#include "app_config.h"

#include "config.h"
#include "config_vfs.h"
#include "master_config.h"
#include "modbus_server_config.h"

int app_config_init(void)
{
    /* 绑定 VFS 后端：后续 config_* 读写落到 /cfg/<key>.json */
    (void)config_vfs_init(NULL);

    /* 注册配置类型：寄存器地址在此直接指定 */
    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);

    return 0;
}
