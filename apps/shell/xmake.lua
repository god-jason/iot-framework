-- apps/shell/xmake.lua - PC roshell 交互示例
if not is_plat("cross") then
    ros_host_app("app-shell", {
        files = { "app_main.c", "app_cmd.c", "app_shell.c",
                  "app_fs.c", "app_master.c" },
        defines = { "SHELL_SHELL_STACK=8192", "SHELL_JOB_STACK=4096",
                    "ROS_PC_REAL_TIME" },
    })
end
