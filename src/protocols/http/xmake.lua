-- src/protocols/http/xmake.lua - 通用 HTTP（ML307 目标改用 src/network/ml307 原生实现）
ros_object("ros-http", {
    scope = "both",
    files = { "*.c" },
    exclude = is_plat("cross") and { "http_client.c" } or nil,
})
