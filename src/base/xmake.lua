-- src/base/xmake.lua - 基础运行库分组
-- 子模块：common（容器 / 字符串 / 日志 / FSM / 测试框架）
--
-- 各子目录在自己的 xmake.lua 中定义目标，本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
