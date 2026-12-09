-- src/drivers/xmake.lua - 外设驱动集合（静态库，按需链接）
--
-- 器件子目录（ads1115 / bmp280 / w25qxx ...）不各自定义目标，统一由
-- "**.c" 递归收编进 drv-lib；新增器件只需建目录并放源码。
ros_object("drv-lib", {
    kind = "static",
    scope = "both",
    files = { "**.c" },
})
