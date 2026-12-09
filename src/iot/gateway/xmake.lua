-- src/iot/gateway/xmake.lua - 采集网关（Modbus 主站 + 平台上报）
--
-- 分层：
--   gateway         主入口（生命周期/加载/启停）
--   gateway_master  协议实例 + 设备集合（轮询/读写）
--   gateway_dev     设备封装（实体 + 值表）
--   gateway_uplink  上报与下行
--   gateway_cmd     调试命令        gateway_test   单元测试（主机）
--
-- JSON 统一走 src/codec/variant（var_t + var_json），不依赖 cJSON。

ros_object("ros-gateway", {
    scope = "both",
    files = {
        "gateway.c",
        "gateway_load.c",
        "gateway_master.c",
        "gateway_dev.c",
        "gateway_uplink.c",
        "gateway_cmd.c",
        "gateway_test.c",
    },
})
