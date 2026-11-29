-- apps/demo/xmake.lua - PC 综合示例（日志 + LED + Shell）
if not is_plat("cross") then
    ros_host_app("app-demo", {
        files = { "app_main.c", "app_cmd.c",
                  path.join(ROS_ROOT, "platforms/pc/pc_shell.c") },
        defines = { "ROS_PC_REAL_DELAY" },
    })
end
