-- src/utils/stream/xmake.lua - 字节流抽象（stream_t）与常用实现

--
-- stream.h / stream.c            抽象 + 基本读写（inline）+ stdio 风格辅助
-- string_stream.h / .c           内存字符串流（无外部依赖，主机也能跑）
-- file_stream.h / .c             文件流（VFS 适配）
-- net_stream.h / .c              TCP 网络流（net_* 适配）
-- uart_stream.h / .c             串口流（hal_uart 适配；PC 侧由 pc_uart.c 提供）
-- spi_stream.h / .c              SPI 流（hal_spi，仅交叉编译）
-- iic_stream.h / .c              I2C 流（hal_i2c，仅交叉编译）
-- can_stream.h / .c              CAN/CAN-FD 流（hal_can，仅提供实现的外设系列）
--
-- 默认 stdio 的解析（任务绑定 → 全局默认 → null io）仍在 src/rtos/core/ros_io.c；
-- stream_* 不做默认流回落，需要时显式传 ros_stdio()。

local files = {
    "stream.c",
    "string_stream.c",
    "file_stream.c",
    "net_stream.c",
    "uart_stream.c",       -- hal_uart 在 PC 侧也有实现（src/platforms/pc/pc_uart.c）
}

-- 其余 HAL 外设只有 MCU 平台实现，主机侧不编入（避免未定义符号）
if is_plat("cross") then
    files[#files + 1] = "spi_stream.c"
    files[#files + 1] = "iic_stream.c"

    -- CAN 仅部分系列提供 HAL 实现（当前 STM32F4）
    local fam = get_config("stm32_family") or "f4"
    if os.isfile(path.join(os.projectdir(), "src/platforms/stm32" .. fam,
                           "hal_can.c")) then
        files[#files + 1] = "can_stream.c"
    end
end

ros_object("ros-stream", {
    scope = "both",
    files = files,
})
