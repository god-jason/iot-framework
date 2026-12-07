-- src/modbus_server/xmake.lua - Modbus 从站（服务端）
--
-- 内容：
--   modbus_server.c/h        从站实现（回调接口 + 寄存器映射表）
--   modbus-server-config.h   从站设备配置结构（串口/地址/波特率/校验等）
ros_object("ros-modbus-server", { scope = "both", files = { "*.c" } })
