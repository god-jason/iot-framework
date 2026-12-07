-- apps/shell/xmake.lua - PC 交互示例（terminal + 应用命令）
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "shell" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-shell", {
        files = { "app_main.c", "app_cmd.c", "app_term.c",
                  "app_fs.c", "app_master.c", "app_config.c", "app_modbus.c",
                  "app_gateway.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "ROS_PC_REAL_TIME",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
        -- 本应用使用 src/command 的 terminal，不再依赖 roshell；
        -- ros-ymodem 的 rz/sz 依赖 roshell raw 模式，一并去掉
        skip_deps = { ["ros-roshell"] = true, ["ros-ymodem"] = true },
    })
end
