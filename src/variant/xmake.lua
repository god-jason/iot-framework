-- src/variant/xmake.lua - 通用值容器（variant）
-- 内容：
--   var.h / var.c            var_t 类型、读写、类型转换、容器生命周期
--   var_json.h / var_json.c  var_t <-> JSON 文本/流（基于 src/json 的 json_in/json_out）
--   struct.h                 X 宏：结构体 <-> var_t / JSON 映射
--   struct_json.c            结构体 <-> JSON 直连实现（基于 src/json）
--   struct_flatten.h/.c      含 vec 的结构体扁平化 / 还原
--   *_test.c                 主机单元测试（由 app-test 汇总执行）
ros_object("ros-variant", { scope = "both", files = { "*.c" } })
