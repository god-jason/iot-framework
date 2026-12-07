-- src/modbus_server/xmake.lua - Modbus 服务端（从站）
--
-- 分层：
--   modbus_server.h/.c            单个实例：modbus_server_t 定义 + 全部实例接口
--   modbus_server_registers.h/.c  寄存器/线圈映射表（区间注册、数组映射、回调绑定）
--   modbus_server_default.h/.c    默认单例（配置 + UART + 接收任务）
--   modbus_server_config.h        从站设备配置结构（串口/地址/波特率/校验等）
ros_object("ros-modbus-server", { scope = "both", files = { "*.c" } })
