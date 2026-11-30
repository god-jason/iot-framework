-- src/gateway/xmake.lua - 采集网关（Modbus 主站 + 平台上报）
--
-- 分层：
--   gateway  主入口（生命周期/加载/启停）
--   gw_poll  采集调度        gw_uplink 上报与下行
--   gw_dev   设备封装        gw_thing  物模型解析/解码
--   gw_bus   连接管理        gw_link   UART/TCP -> stream_t
--   gw_cmd   调试命令        gw_test   单元测试（主机）
--
-- JSON 统一走 src/variant（var_t + var_json），不依赖 cJSON。

ros_object("ros-gateway", {
    scope = "both",
    files = {
        "gateway.c",
        "gw_thing.c",
        "gw_link.c",
        "gw_master.c",
        "gw_dev.c",
        "gw_poll.c",
        "gw_uplink.c",
        "gw_cmd.c",
        "gw_test.c",
    },
})
