/*
 * master_config.c - 平台接入配置类型的注册入口
 */

#include "master_config.h"

#include "config.h"

int master_cfg_register(void)
{
    /* 静态项保证重复调用时指针一致，config_register 视作幂等 */
    static const config_item_t item = {
        MASTER_CFG_KEY, "master_cfg_t", (uint16_t)MASTER_CFG_REG_ADDR,
        (uint16_t)sizeof(master_cfg_t),
        master_cfg_t_to_json_stream, master_cfg_t_from_json_stream,
        master_cfg_t_flatten, master_cfg_t_unflatten
    };

    return config_register(&item);
}
