/*
 * app_gateway.c - STM32F407VE 采集网关入口
 *
 * 加载/采集/上报全部由 src/gateway 完成；f407ve 由 gateway_cmd
 * （gw load/start）触发运行，这里只做初始化与协议注册。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "modbus_protocol.h"
#include "log.h"

int app_gateway_init(void)
{
    (void)modbus_protocol_register();

    if (gateway_init() != GATEWAY_OK) {
        LOG_E("gw", "init failed");
        return -1;
    }
    LOG_I("gw", "ready (dir=%s)", GATEWAY_DEFAULT_DIR);
    return 0;
}

void app_gateway_deinit(void)
{
    gateway_unload();
}
