-- src/storage/fs/xmake.lua - 通用文件系统接口 + VFS + 各后端
-- 测试文件 fs_test.c 由 ros_object 默认排除，仅进入 app-test。
-- fs_mfs.c 依赖 STM32F4 Cube HAL，仅在 F4 交叉编译时补充芯片宏。
local fs_defines = nil
if is_plat("cross") and ROS_FAMILY == "f4" then
    fs_defines = { "USE_HAL_DRIVER", ROS_CHIP }
end

ros_object("ros-fs", {
    scope = "both",
    files = { "*.c" },
    defines = fs_defines,
})
