-- src/kernel/xmake.lua - 实时内核（目标：ros-rtos）
--
-- 内核源码、头文件、测试与内存分配器（ros_mem.c）平铺在本目录；
-- *_test.c 由 ros_object 默认排除，仅由 app-test 递归收集。
ros_object("ros-rtos", {
    scope = "both",
    files = { "*.c" },
})
