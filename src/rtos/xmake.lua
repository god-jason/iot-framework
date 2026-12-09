-- src/rtos/xmake.lua - 内核与底层分组（core / hal / mem / scheduler）
--
-- 各子目录在自己的 xmake.lua 中定义目标（ros-rtos / ros-mem / ros-scheduler）；
-- hal 仅头文件，没有独立目标。本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
