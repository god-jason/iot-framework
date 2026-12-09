-- src/platforms/avr/xmake.lua - AVR 平台层（当前默认不参与构建）
ROS_PLATFORM_NAME = "avr"
ros_object("plat-avr", {
    scope = "none",
    files = { "*.c" },
    defines = { "ROS_PLATFORM_AVR" },
    default = false,
})
