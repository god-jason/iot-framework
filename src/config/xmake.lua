-- src/config/xmake.lua
-- 存储核心：不绑定具体介质，由应用注入 set/get/exists/delete 回调；
-- config_cmd.c 提供 cfg 命令（依赖 terminal/command）
ros_object("ros-config", {
    scope = "both",
    files = { "config.c", "config_cmd.c" },
})
