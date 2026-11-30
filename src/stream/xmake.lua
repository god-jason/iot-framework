-- src/stream/xmake.lua - 字节流抽象（stream_t）与常用实现
--
-- stream.h / stream.c            抽象 + 基本读写（inline）+ stdio 风格辅助
-- stream_file.h / stream_file.c  文件流（VFS 适配）
-- stream_net.h / stream_net.c    TCP 网络流（net_* 适配）
--
-- 默认 stdio 的解析（任务绑定 → 全局默认 → null io）仍在 src/rtos/ros_io.c；
-- stream_* 不做默认流回落，需要时显式传 ros_stdio()。

ros_object("ros-stream", {
    scope = "both",
    files = {
        "stream.c",
        "stream_file.c",
        "stream_net.c",
    },
})
