-- src/platforms/pc/xmake.lua - PC 平台层（主机目标）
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
        -- PC 默认 shell 入口（口令 hello 开启 roshell）仅按需显式加入；
        -- apps/shell 已改用 src/common/command 的 terminal_default，不使用本文件
        -- pc_main.c 由单独的 plat-board-pc 目标编译，避免静态库内出现 main
        exclude = { "pc_shell.c", "pc_main.c" },
    })
end
