-- apps/test/xmake.lua - PC 单元测试（框架 + 内嵌 *_test.c）
--
-- 自测入口：内核（src/kernel）与各组件（src/<group>/<module>）统一递归收集；
-- 目录目标默认排除测试文件，这里显式加入。
if not is_plat("cross") then
    local project = get_config("project_name") or ""
    if project == "" then project = "test" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "pc"

    ros_host_app("app-test", {
        files = { "app_main.c",
                  "../../src/kernel/*_test.c",
                  "../../src/common/*_test.c",
                  "../../src/config/*_test.c",
                  "../../src/*/*/*_test.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        -- 与 ros-roshell 的主机配置一致
        defines = { "RS_MATH_ENABLE=1",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
    })
end
