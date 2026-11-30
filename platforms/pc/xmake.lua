-- platforms/pc/xmake.lua - PC 平台层（主机目标）
--
-- 两个目标分工明确：
--   plat-board-pc   板级入口（pc_main.c：main + app 任务创建），由可执行目标依赖
--   plat-pc 平台层（时钟/调度/IO 模拟），由 ros-lib-pc 聚合
if not is_plat("cross") then
    -- 版本信息里的平台名取 platforms 下的子目录名
    ROS_PLATFORM_NAME = "pc"

    -- PC 入口（main + app 任务创建），供各主机可执行目标依赖
    ros_object("plat-board-pc", {
        scope = "none",
        files = { "pc_main.c" },
    })

    ros_object("plat-pc", {
        scope = "host",
        files = { "*.c" },
        -- shell 进入逻辑按应用选择：apps/shell 用 app_shell.c，
        -- 其他应用需要默认实现时显式加入本文件（见 apps/demo/xmake.lua）
        -- pc_main.c 由单独的 plat-board-pc 目标编译，避免静态库内出现 main
        exclude = { "pc_shell.c", "pc_main.c" },
    })
end
