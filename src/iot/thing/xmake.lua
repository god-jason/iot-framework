-- src/iot/thing/xmake.lua - 物模型定义与模型解析
--
-- 内容：
--   thing.h / thing.c   物模型（properties/events/services）解析、持久化与注册表
--   thing_test.c        主机单元测试（由 app-test 汇总执行）
--
-- 寄存器/位图编解码已移入 src/protocols/modbus/modbus_decode.c（依赖 thing 的模型定义）。
ros_object("ros-thing", { scope = "both", files = { "*.c" } })
