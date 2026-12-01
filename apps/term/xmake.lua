-- apps/term/xmake.lua - PC terminal 交互示例
--
-- 把 PC 平台的 UART1（stdin/stdout）接到 src/command 的终端上，
-- 交互测试异步命令/暂停恢复：
--   xmake r app-term
--   > help
--   > sleep 3000          （异步 job 1）
--   > bg sleep 5000       （异步 job 2）
--   > jobs
--   > pause 1
--   > resume 1
--   > kill 2
--   > exit
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "term" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-term", {
        files = { "app_main.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "ROS_PC_REAL_TIME",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
    })
end
