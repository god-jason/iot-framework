-- apps/shell/xmake.lua - PC roshell 交互示例
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "shell" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-shell", {
        files = { "app_main.c", "app_cmd.c", "app_shell.c",
                  "app_fs.c", "app_master.c", "app_config.c", "app_modbus.c",
                  "app_modbus_server.c", "app_gateway.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "SHELL_SHELL_STACK=8192", "SHELL_JOB_STACK=4096",
                    "ROS_PC_REAL_TIME",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
    })
end
