-- src/codec/json/xmake.lua - JSON 流式接口
-- 内容：
--   json_out.h / json_out.c   JSON 流式序列化（stream_t）
--   json_in.h / json_in.c     JSON 流式反序列化（stream_t，回调）
--   json_out_test.c           输出单元测试（由 app-test 汇总执行）
--   json_in_test.c            输入单元测试（由 app-test 汇总执行）
ros_object("ros-json", { scope = "both", files = { "*.c" } })
