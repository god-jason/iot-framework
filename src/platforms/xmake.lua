-- src/platforms/xmake.lua - 平台层分组
-- 子目录：pc / stm32 / stm32f1 / stm32f4 / stm32h7 / avr
--
-- 各子目录在自己的 xmake.lua 中按 is_plat() 定义目标（plat-* / plat-board-* / plat-boot-*），
-- stm32/bootloader 由各板级目标显式编译，没有独立目标。本文件只负责向下引入。
for _, dir in ipairs(os.dirs(path.join(os.scriptdir(), "*"))) do
    if os.isfile(path.join(dir, "xmake.lua")) then
        includes(dir)
    end
end
