-- src/codec/struct/xmake.lua - 结构体 <-> JSON / 扁平化
--
-- 内容：
--   struct.h                 X 宏：结构体 <-> var_t / JSON 映射
--   struct_json.c            结构体 <-> JSON 直连实现（基于 src/codec/json）
--   struct_flatten.h/.c      含 vec 的结构体扁平化 / 还原
--   *_test.c                 主机单元测试（由 app-test 汇总执行）
ros_object("ros-struct", { scope = "both", files = { "*.c" } })
