-- src/hal/xmake.lua - 硬件抽象接口分组
-- 子模块：api（hal_*.h，仅头文件，无独立目标）
--
-- 具体实现在 src/platforms/<plat> 下；本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
