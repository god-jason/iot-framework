-- src/modbus_server/xmake.lua - Modbus 从站（服务端）
--
-- 内容：
--   modbus_server.h          公共入口（回调接口 + 手动实例 + 单例服务）
--   modbus_server_regs.h/.c  寄存器映射表与 poll 处理
--   modbus_server_svc.h/.c   单例服务（配置 + UART + 接收任务）
--   modbus_server_if.c       回调接口一次性 RTU 处理
--   modbus_server_io.c       手动实例：绑定流 + tick 拼包/拆包
--   modbus_server_config.h   从站设备配置结构（串口/地址/波特率/校验等）
ros_object("ros-modbus-server", { scope = "both", files = { "*.c" } })
