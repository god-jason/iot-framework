-- apps/timing/xmake.lua - PC 延时精度测试（实时模式）
if not is_plat("cross") then
    ros_host_app("ros-timing", {
        files = { "app_main.c" },
        defines = { "ROS_PC_REAL_TIME" },
    })
end
