-- apps/timing/xmake.lua - PC 延时精度测试（实时模式）
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "timing" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-timing", {
        files = { "app_main.c", path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "ROS_PC_REAL_TIME",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
    })
end
