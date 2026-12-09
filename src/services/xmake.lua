-- src/services/xmake.lua - 通用系统服务分组
-- 子模块：app（启动 / banner / 版本）/ params（参数表）/ jobs（定时任务）
--
-- 各子目录在自己的 xmake.lua 中定义目标，本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
