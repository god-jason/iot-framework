-- src/storage/xmake.lua - 存储与升级分组
-- 子模块：fs / mfs / rofs / fkv / storage / config / fota
--
-- 各子目录在自己的 xmake.lua 中定义目标，本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
