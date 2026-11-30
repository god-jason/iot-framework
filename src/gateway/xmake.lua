-- src/gateway/xmake.lua - 采集网关（Modbus 主站 + 平台上报）
--
-- 分层：
--   gateway  主入口（生命周期/加载/启停）
--   gateway_poll  采集调度        gateway_uplink 上报与下行
--   gateway_dev   设备封装        gateway_thing  物模型解析/解码
--   gateway_bus   连接管理        gateway_link   UART/TCP -> stream_t
--   gateway_cmd   调试命令        gateway_test   单元测试（主机）
--
-- JSON 统一走 src/variant（var_t + var_json），不依赖 cJSON。

ros_object("ros-gateway", {
    scope = "both",
    files = {
        "gateway.c",
        "gateway_thing.c",
        "gateway_link.c",
        "gateway_master.c",
        "gateway_dev.c",
        "gateway_poll.c",
        "gateway_uplink.c",
        "gateway_cmd.c",
        "gateway_test.c",
    },
})
