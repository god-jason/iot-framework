-- src/protocols/mqtt/xmake.lua - 通用 MQTT（ML307 目标改用 src/network/ml307 原生实现）
ros_object("ros-mqtt", {
    scope = "both",
    files = { "*.c" },
    exclude = is_plat("cross") and { "mqtt.c" } or nil,
})
