-- vendor/zlib-deflate-nostdlib/xmake.lua - DEFLATE/zlib 解压（无 libc 依赖）
--
-- 注意：一次性解压 API，输出缓冲需容纳完整解压数据（官方保证 <=32KB）。
-- 暂不接入 Bootloader，也不加入汇总库：scope=none + default=false，
-- 需要时再显式加入 deps 或单独构建。
ros_object("vendor-zlib-deflate-nostdlib", {
    scope = "none",
    default = false,
    files = { "inflate.c" }
})
