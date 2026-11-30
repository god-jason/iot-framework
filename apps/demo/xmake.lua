-- apps/demo/xmake.lua - PC 综合示例（日志 + LED + Shell）
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "demo" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-demo", {
        files = { "app_main.c", "app_cmd.c",
                  path.join(ROS_ROOT, "platforms/pc/pc_shell.c"),
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "ROS_PC_REAL_DELAY",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
    })
end
