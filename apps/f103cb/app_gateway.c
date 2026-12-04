/*
 * app_gateway.c - STM32F103CBT6 采集网关入口
 *
 * 配置加载（config 二进制/JSON 文本）、主站创建、设备挂载与采集
 * 全部由 src/gateway 完成；本文件只做初始化。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "modbus_protocol.h"
#include "log.h"

int app_gateway_init(void)
{
    (void)modbus_protocol_register();   /* gateway_start 创建 master 前需要 */

    if (gateway_init() != GATEWAY_OK) {
        LOG_E("gw", "init failed");
        return -1;
    }
    if (gateway_start() != GATEWAY_OK) {
        LOG_E("gw", "start failed");
        return -1;
    }
    LOG_I("gw", "started (config)");
    return 0;
}

void app_gateway_deinit(void)
{
    gateway_unload();
}
