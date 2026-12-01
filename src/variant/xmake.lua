-- src/variant/xmake.lua - 通用值容器（variant）
-- 内容：
--   var.h / var.c            var_t 类型、读写、类型转换、容器生命周期
--   var_json.h / var_json.c  var_t <-> JSON 文本（自带精简解析器/打印器）
--   var_json_stream.h/.c     var_t <-> JSON 流式互转（stream_t）
--   var_json_internal.h      两者共享的打印原语（内部）
--   struct.h                 X 宏：结构体 <-> var_t / JSON 映射
--   struct_flatten.h/.c      含 vec 的结构体扁平化 / 还原
--   *_test.c                 主机单元测试（由 app-test 汇总执行）
ros_object("ros-variant", { scope = "both", files = { "*.c" } })
