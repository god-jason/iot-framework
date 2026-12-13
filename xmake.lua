--[[
    robotos 统一构建脚本（xmake >= 2.8）

    主机（Windows / Linux）：
        xmake f -c                          # 重新配置（自动识别主机平台）
        xmake b -r                          # 全量构建
        xmake r app-test                    # 运行单元测试
        xmake b app-demo                    # 只构建综合示例
        xmake b app-shell                   # 只构建 Shell 交互示例

    STM32（arm-none-eabi-gcc）：
        # F1 固件（纯寄存器，不需要 Cube HAL）
        xmake f -p cross --stm32_family=f1 --cube_hal_dir="" ^
                --sdk=C:\xpack-arm-none-eabi-gcc-15.2.1-1.1 ^
                --bin=C:\xpack-arm-none-eabi-gcc-15.2.1-1.1\bin -c
        xmake b app-fw-f103rc

        本机HAL目录：C:\Users\jason\AppData\Local\Arm\Packs\Keil\STM32F4xx_DFP\2.17.0\Drivers\STM32F4xx_HAL_Driver

        # F4 固件（需要 Cube HAL 源码）
        xmake f -p cross --stm32_family=f4 --stm32_chip=STM32F407xx ^
                --cube_hal_dir=C:\path\to\STM32F4xx_HAL_Driver ^
                --sdk=... --bin=... -c
        xmake b app-fw-f407ve

    目录结构（src 下 common/kernel/app 为一级模块，其余为一级分组 / 二级模块）：
        src/common/      -> ros-common（容器 / 字符串 / 日志 / crontab / datetime）
        src/kernel/      -> ros-rtos（实时内核 + 内存分配器）
        src/app/         -> ros-app（启动 / banner / 版本）
        src/command/     -> ros-command（命令表框架与内建命令）
        src/config/      -> ros-config（配置注册与持久化后端）
        src/hal/         -> 硬件抽象接口（仅头文件，无独立目标）
        src/<group>/<x>/ -> ros-<x>（业务/算法组件，一级分组仅用于组织）
        src/network/ml307/ -> mod-ml307（模组后端）
        src/platforms/<x>/ -> plat-<x>（平台层）/ plat-board-<x>（板级）/ plat-boot-<x>（Bootloader 板级）
        src/drivers/   -> drv-lib（器件驱动静态库，**.c 递归收编）
        apps/<x>/    -> app-<x>（应用对象）/ app-fw-<x>（固件）/ app-fw-<x>-boot（Bootloader 固件）

    命名规则：<目录前缀>-<名称>
        ros-*          src/            内核与组件（ros-rtos / ros-fs / ros-roshell ...）
        drv-*          src/drivers/    器件驱动（drv-lib）
        mod-*          src/network/ml307/  外设模块（mod-ml307）
        plat-*         src/platforms/  平台层与板级（plat-pc / plat-board-f407ve / plat-hal-stm32f4）
        app-*          apps/           应用（app-demo / app-fw-f407ve / app-fw-f407ve-boot）
        ros-lib-*      根脚本          聚合静态库（ros-lib-pc / ros-lib-stm32，供外部工程）
]]

add_rules("mode.debug", "mode.release")

set_project("robotos")
set_version("1.0.0")

-- ============================================================================
-- 配置选项
-- ============================================================================

option("stm32_family")
    set_default("f4")
    set_values("f1", "f4", "h7")
    set_description("STM32 系列：决定 CPU/FPU 选项与 ROS_STM32_Fx 宏（仅 cross 平台）")
option_end()

option("cube_hal_dir")
    set_default("")
    set_description("STM32Cube HAL 目录（可传 .../STM32F4xx_HAL_Driver、STM32H7xx_HAL_Driver 或其 Inc）；留空则跳过依赖 Cube HAL 的平台文件")
option_end()

option("stm32_chip")
    set_default("STM32F407xx")
    set_description("目标芯片型号宏（如 STM32F407xx），仅 cross 平台使用")
option_end()

option("stm32_toolchain")
    set_default("arm-none-eabi-gcc")
    set_description("STM32 交叉工具链名（默认下文自定义的 arm-none-eabi-gcc，亦可填 xmake 内置 gnu-rm）")
option_end()

option("dfp_inc")
    set_default("")
    set_description("Keil STM32F1xx_DFP 的 Device/Include 目录（留空则自动探测）")
option_end()

option("cmsis_inc")
    set_default("")
    set_description("CMSIS Core/Include 目录（留空则自动探测）")
option_end()

option("trace")
    set_default("on")
    set_values("on", "off")
    set_description("编译期启用 trace；off 时所有 ROS_TRACE_* 宏为空、零 RAM/ROM 开销")
option_end()

option("log_level")
    set_default("info")
    set_values("none", "error", "warn", "info", "debug")
    set_description("全局日志级别；必须作用于每个编译单元（不能只在 binary 目标上定义）")
option_end()

option("compiler_name")
    set_default("GCC")
    set_description("版本信息中的编译器标识（COMPILER 宏，可按需带版本号）")
option_end()

option("project_name")
    set_default("")
    set_description("强制覆盖版本信息中的项目名（PROJECT 宏）；留空则用 apps 子目录名")
option_end()

option("project_version")
    set_default("")
    set_description("强制覆盖版本信息中的版本号（VERSION 宏）；留空则用 apps 子目录默认值")
option_end()

option("license")
    set_default("MIT")
    set_description("版本信息中的许可证（LICENSE 宏）")
option_end()

option("copyright")
    set_default("Copyright (c) 2026 zgwit Ltd")
    set_description("版本信息中的版权声明（COPYRIGHT 宏）")
option_end()

-- ============================================================================
-- 工具链
-- ============================================================================

toolchain("arm-none-eabi-gcc")
    set_kind("cross")
    set_description("GNU Arm Embedded Toolchain (arm-none-eabi-gcc)")
    set_toolset("cc", "arm-none-eabi-gcc")
    set_toolset("cxx", "arm-none-eabi-g++")
    set_toolset("as", "arm-none-eabi-gcc")
    set_toolset("ar", "arm-none-eabi-ar")
    set_toolset("ld", "arm-none-eabi-gcc")
    set_toolset("sh", "arm-none-eabi-gcc")
    set_toolset("strip", "arm-none-eabi-strip")
    set_toolset("objcopy", "arm-none-eabi-objcopy")
toolchain_end()

-- ============================================================================
-- 全局构建上下文（供各子目录 xmake.lua 使用）
-- ============================================================================

ROS_ROOT      = os.projectdir()
ROS_OBJ_HOST  = {}
ROS_OBJ_CROSS = {}
ROS_INCLUDEDIRS = {}

local family  = get_config("stm32_family") or "f4"
local hal_dir = get_config("cube_hal_dir") or ""
local chip    = get_config("stm32_chip") or "STM32F407xx"

-- F1 精简固件不链接文件系统（ros-fs/mfs/littlefs/rofs），编译期也不定义
-- FS_ENABLE，使 FS 相关代码路径与 cmd_ctx_t.cwd 一并裁掉，避免 VFS/stdio 依赖。
ROS_FS_ENABLED = not (is_plat("cross") and family == "f1")

-- 归一化到 <...>/STM32F4xx_HAL_Driver 目录
local hal_root = ""
if hal_dir ~= "" then
    hal_root = (hal_dir:gsub("[/\\]+$", ""))
    if path.basename(hal_root):lower() == "inc" then
        hal_root = path.directory(hal_root)
    end
end
ROS_HAL_ROOT   = hal_root
ROS_HAL_DRV    = (hal_root ~= "") and path.directory(hal_root) or ""
ROS_HAL_INC    = (hal_root ~= "") and path.join(hal_root, "Inc") or ""
ROS_HAL_SRC    = (hal_root ~= "") and path.join(hal_root, "Src") or ""
ROS_FAMILY     = family
ROS_CHIP       = chip

-- 版本信息宏：
--   COMPILER / LICENSE / COPYRIGHT 全局注入；
--   PROJECT / VERSION 由 apps/<name>/xmake.lua 指定；
--   PLATFORM 由 src/platforms/<name>/xmake.lua 指定。
ROS_COMPILER = get_config("compiler_name") or "GCC"
ROS_PLATFORM_NAME = nil

-- 在 Keil / CMSIS pack 的常见安装位置查找已安装的版本目录
local function ros_find_pack_version(rel)
    local roots = {
        path.join(os.getenv("LOCALAPPDATA") or "", "Arm", "Packs", rel),
        path.join("C:/Keil_v5/ARM/PACK", rel)
    }
    for _, root in ipairs(roots) do
        for _, ver in ipairs(os.dirs(path.join(root, "*"))) do
            return ver
        end
    end
    return nil
end

-- DFP / CMSIS 头文件目录（F1 的寄存器实现与板级文件需要）
local dfp_pack   = ros_find_pack_version("Keil/STM32F1xx_DFP")
local cmsis_pack = ros_find_pack_version("ARM/CMSIS")
ROS_DFP_INC = get_config("dfp_inc") or ""
if ROS_DFP_INC == "" and dfp_pack then
    ROS_DFP_INC = path.join(dfp_pack, "Device", "Include")
end
ROS_CMSIS_INC = get_config("cmsis_inc") or ""
if ROS_CMSIS_INC == "" and cmsis_pack then
    ROS_CMSIS_INC = path.join(cmsis_pack, "CMSIS", "Core", "Include")
end
local cmsis_dev_inc = ""
if family == "f4" and ROS_HAL_DRV ~= "" then
    cmsis_dev_inc = path.join(ROS_HAL_DRV, "CMSIS", "Device", "ST", "STM32F4xx", "Include")
end

-- 头文件搜索路径：src/<group>/<module> + src/drivers + src/platforms
-- 统一转成绝对路径：各子目录 xmake.lua 中的相对 include 会以该目录为基准解析
do
    local function ap(p) return path.join(ROS_ROOT, p) end
    local incs = { ap("src"), ap("src/common"), ap("src/app"), ap("src/command"), ap("src/config"),
                   ap("src/hal"), ap("src/drivers"), ap("src/kernel"),
                   ap("src/platforms"), ap("src/platforms/pc"),
                   ap("src/platforms/stm32"),
                   ap("src/platforms/stm32/bootloader") }
    -- 板级头（board.h / partition.h）各系列同名：只把当前系列目录加入搜索路径，
    -- 避免 stm32f1/stm32f4 的 board.h 互相覆盖。
    if is_plat("cross") then
        incs[#incs + 1] = ap("src/platforms/stm32" .. family)
    end
    -- src/<group>/<module>：所有叶子目录都进搜索路径；common / kernel / app / command / config / hal 为一级模块，单独加入
    -- 平台层子目录单独管理（系列目录互斥），器件子目录由驱动按 "器件/头文件" 引用，均跳过
    for _, d in ipairs(os.dirs("src/*/*")) do
        if not d:find("^src/platforms/") and not d:find("^src/drivers/") then
            incs[#incs + 1] = ap(d)
        end
    end
    if is_plat("cross") then
        if ROS_HAL_INC ~= "" then incs[#incs + 1] = ROS_HAL_INC end
        if cmsis_dev_inc ~= "" then incs[#incs + 1] = cmsis_dev_inc end
        if ROS_CMSIS_INC ~= "" then incs[#incs + 1] = ROS_CMSIS_INC end
        if ROS_DFP_INC ~= "" then incs[#incs + 1] = ROS_DFP_INC end
        if family == "f4" and ROS_CMSIS_INC ~= "" then incs[#incs + 1] = ROS_CMSIS_INC end
    end
    ROS_INCLUDEDIRS = incs
end

-- ============================================================================
-- 通用配置辅助
-- ============================================================================

local function ros_cpuflags()
    if family == "f1" then
        return { "-mcpu=cortex-m3", "-mthumb" }
    elseif family == "h7" then
        return { "-mcpu=cortex-m7", "-mthumb", "-mfpu=fpv5-d16", "-mfloat-abi=hard" }
    end
    return { "-mcpu=cortex-m4", "-mthumb", "-mfpu=fpv4-sp-d16", "-mfloat-abi=hard" }
end

local function ros_trace_defines()
    if get_config("trace") == "off" then
        add_defines("ROS_USE_TRACE=0")
    end
end

-- 交叉编译目标的公共宏（arch / 系列 / 内存后端 / F1 裁剪）
local function ros_cross_defines(extra)
    add_defines("ROS_PLATFORM_STM32", "ROS_STM32_" .. family:upper())
    -- cross 目标不使用 src/protocols/mqtt（由 ML307 原生实现），client 接收缓冲只留占位
    add_defines("MQTT_BUF_MAX=1")
    if family == "f1" then
        add_defines("ROS_USE_TRACE=0")
        -- F1 的 tickless 仍为 WFI 占位（未做 LPTIM 补偿），先关闭避免 tick 失真
        add_defines("ROS_USE_TICKLESS=0")
        add_defines("ROS_MEM_HEAP_SIZE=12288")
        add_defines("ML307_NET_MAX_SOCKETS=1", "ML307_NET_RX_MAX=256")
        add_defines("NET_STREAM_TX_MAX=64", "NET_STREAM_RX_MAX=64")
        -- F1 堆紧张：调度器任务表只需 3 个槽位，减半降低堆占用
        add_defines("SCHEDULER_MAX_ENTRIES=4")
        -- F1 栈紧张：var_json 中间解析按最小可用配置裁剪（键/字符串/嵌套深度）
        add_defines("VAR_JSON_MAX_DEPTH=8", "VJ_KEY_MAX=32", "VJ_STR_MAX=128")
        -- F1 精简固件：组件初始化不自动注册 roshell 命令
        add_defines("ROS_NO_CMD_AUTO_REGISTER")
        add_cflags("-Os", { force = true })
    elseif family == "f4" or family == "h7" then
        -- F4/H7 SRAM 充足：内核 TLSF 堆从默认 32KB 调到 64KB
        add_defines("ROS_MEM_HEAP_SIZE=65536")
        if family == "h7" then
            -- H7 板级 SYSCLK 480MHz；缺这个宏时 trace 时基按 72MHz 换算，
            -- 所有时间戳/周期统计整体偏离，tickless 补偿也会失真
            add_defines("ROS_TRACE_CLOCK_HZ=480000000", "ROS_USE_TICKLESS=0")
        end
        if family == "f4" then
            -- SysTick/tickless 时基与板级 SYSCLK 一致（默认宏为 72MHz）
            add_defines("ROS_TRACE_CLOCK_HZ=168000000")
            -- tickless 空闲补偿存在“tick 推进与实际时间不一致”的问题，
            -- 精度优先：f4 关闭 tickless，使用固定 1ms SysTick（误差 ≤1 tick）
            add_defines("ROS_USE_TICKLESS=0")
        end
    end
    ros_trace_defines()
    if extra then
        add_defines(extra)
    end
end

-- 交叉编译目标公共编译参数（CPU / 段 / 调试信息）
local function ros_cross_flags()
    for _, flag in ipairs(ros_cpuflags()) do
        add_cflags(flag, { force = true })
        add_asflags(flag, { force = true })
    end
    add_cflags("-ffunction-sections", "-fdata-sections", "-fno-common", { force = true })
    add_cflags("-g", { force = true })
    -- GCC 15 起 -Os 默认启用 CRC 循环识别（-foptimize-crc），会把逐位 CRC
    -- 改写为约 1KB 的查表实现。固件要求保留最原始的位运算，硬件加速统一
    -- 由平台 hal_crc 实现提供，因此这里强制关闭。
    add_cflags("-fno-optimize-crc", { force = true })
end

function ros_host_defines()
    add_defines("ROS_PLATFORM_PC")
    -- 主机示例/测试启用完整物模型（事件、服务）
    add_defines("THING_ENABLE_EVENT=1", "THING_ENABLE_SERVICE=1")
    if is_plat("windows", "mingw") then
        add_defines("_WIN32_WINNT=0x0600")
    else
        add_defines("_GNU_SOURCE")
    end
    ros_trace_defines()
end

function ros_host_links()
    if is_plat("windows", "mingw") then
        add_links("m", "ws2_32", "advapi32", "iphlpapi", "winmm")
    else
        add_links("m", "pthread")
    end
end

-- 为可执行目标生成链接 map 文件（<targetfile>.map）
function ros_enable_mapfile()
    after_load(function (target)
        if target:kind() == "binary" then
            local mapfile = target:targetfile() .. ".map"
            mapfile = mapfile:gsub("\\", "/")
            target:add("ldflags", "-Wl,-Map=" .. mapfile, { force = true })
        end
    end)
end

-- 固件构建后导出 hex/bin 并打印 map 路径
-- 生成 hex/bin/elf/map；opts.ota = true 时再生成带 fota 包头的 .ota 文件
function ros_fw_objcopy(opts)
    opts = opts or {}
    local ota_tool = path.join(ROS_ROOT, "tools", "build_ota.py")
    after_build(function (target)
        local elf = target:targetfile()
        if not os.isfile(elf) then
            return
        end
        local oc  = target:tool("objcopy") or "arm-none-eabi-objcopy"
        local dir = target:targetdir()
        local hex = path.join(dir, target:basename() .. ".hex")
        local bin = path.join(dir, target:basename() .. ".bin")
        local map = elf .. ".map"
        local elf_out = path.join(dir, target:basename() .. ".elf")
        os.execv(oc, { "-O", "ihex", elf, hex })
        os.execv(oc, { "-O", "binary", elf, bin })
        if elf ~= elf_out then
            os.cp(elf, elf_out)
        end
        cprint("${green}[firmware] HEX: %s${clear}", hex)
        cprint("${green}[firmware] BIN: %s${clear}", bin)
        cprint("${green}[firmware] ELF: %s${clear}", elf_out)
        if os.isfile(map) then
            cprint("${green}[firmware] MAP: %s${clear}", map)
        else
            cprint("${yellow}[firmware] MAP 未生成: %s${clear}", map)
        end

        -- 固件 bin -> 带 OTA 包头的 .ota（工具见 tools/build_ota.py）
        if opts.ota then
            local ota = path.join(dir, target:basename() .. ".ota")
            local argv = { ota_tool, "--bin", bin, "-o", ota }
            if opts.ota_compress then
                table.insert(argv, "--compress")
            end
            if os.isfile(ota) then
                os.rm(ota)
            end
            local pys = { "python", "python3" }
            local env_py = os.getenv("PYTHON")
            if env_py and env_py ~= "" then
                table.insert(pys, 1, env_py)
            end
            -- 逐个候选尝试（python 可能是 Python 2 或缺失），但全部失败时必须
            -- 让构建失败：否则会产出一个"没有 OTA 包"的成功固件。
            local last_err = nil
            -- 注意：xmake 的 Lua 沙箱没有 pcall，用 try/catch 捕获执行失败
            for _, py in ipairs(pys) do
                if not os.isfile(ota) then
                    try {
                        function ()
                            os.execv(py, argv)
                        end,
                        catch {
                            function (errors)
                                last_err = errors
                            end
                        }
                    }
                end
            end
            if os.isfile(ota) then
                cprint("${green}[firmware] OTA: %s${clear}", ota)
            else
                raise("OTA 生成失败（需要 Python 3）：%s", tostring(last_err))
            end
        end
    end)
end

local function ros_exclude_tests()
    remove_files("*_test.c", "test_*.c")
end

-- 目标公共头文件与告警
local function ros_target_common(opts)
    set_languages("c99")
    set_warnings("all")
    add_cflags("-Wextra", "-Wshadow", "-Wformat=2", { force = true })
    -- 全局宏：写在二进制目标（ros_firmware）上的 add_defines 不会传递给任何 .c，
    -- 因此日志级别在这里统一注入到每个目录/应用对象目标。
    add_defines("LOG_LEVEL=LOG_LEVEL_" .. string.upper(get_config("log_level") or "info"))
    add_defines("COMPILER=\"" .. ROS_COMPILER .. "\"")
    -- 文件系统命令需要 cmd_ctx_t 携带 cwd；所有共享 cmd_ctx_t 的目标必须一致
    if ROS_FS_ENABLED then
        if ROS_FS_ENABLED then
            add_defines("FS_ENABLE=1")
        end
    end
    add_defines("LICENSE=\"" .. (get_config("license") or "MIT") .. "\"")
    add_defines("COPYRIGHT=\"" ..
                (get_config("copyright") or "Copyright (c) 2026 zgwit Ltd") .. "\"")
    add_includedirs(ROS_INCLUDEDIRS)
    if opts and opts.includedirs then
        add_includedirs(opts.includedirs)
    end
    if opts and opts.defines then
        add_defines(opts.defines)
    end
end

-- ============================================================================
-- 子目录目标辅助函数
-- ============================================================================

-- 注册一个目录目标。
--   name          目标名
--   opts.kind     "object"（默认）或 "static"
--   opts.scope    "both"（默认）/ "host" / "cross" / nil（不加入汇总列表）
--   opts.files    源文件通配（默认 {"*.c"}）
--   opts.exclude  要排除的文件
--   opts.defines  额外宏
--   opts.includedirs 额外头文件目录
--   opts.keep_tests   true 时保留 *_test.c
--   opts.default  是否默认构建（默认 true）
function ros_object(name, opts)
    opts = opts or {}
    target(name)
        set_kind(opts.kind or "object")
        ros_target_common(opts)
        if is_plat("cross") then
            set_toolchains(get_config("stm32_toolchain") or "arm-none-eabi-gcc")
            set_optimize("smallest")
            ros_cross_defines()
            ros_cross_flags()
        else
            set_toolchains("gcc")
            ros_host_defines()
        end
        if opts.cflags then
            add_cflags(opts.cflags, { force = true })
        end
        add_files(opts.files or { "*.c" })
        if opts.exclude then
            remove_files(opts.exclude)
        end
        if not opts.keep_tests then
            ros_exclude_tests()
        end
        if opts.default == false then
            set_default(false)
        end
    target_end()

    local scope = opts.scope or "both"
    if scope == "both" then
        table.insert(ROS_OBJ_HOST, name)
        table.insert(ROS_OBJ_CROSS, name)
    elseif scope == "host" then
        table.insert(ROS_OBJ_HOST, name)
    elseif scope == "cross" then
        table.insert(ROS_OBJ_CROSS, name)
    end
end

-- 主机可执行目标：统一入口，应用只给文件与专属宏/依赖
--   name          目标名（app-demo / app-shell / app-test / app-timing）
--   opts.files    源文件列表（默认 {"app_main.c"}）
--   opts.defines  额外宏（如 ROS_PC_REAL_TIME / RS_MATH_ENABLE=1）
--   opts.deps     额外依赖目标（默认自动依赖 ros-lib-pc + plat-board-pc）
--   opts.skip_deps 从默认依赖中剔除的目标表，如 { ["ros-roshell"] = true }
function ros_host_app(name, opts)
    opts = opts or {}
    target(name)
        set_kind("binary")
        set_toolchains("gcc")
        set_languages("c99")
        set_warnings("all")
        add_cflags("-Wextra", "-Wshadow", "-Wformat=2", { force = true })
        ros_host_defines()
        add_defines("COMPILER=\"" .. ROS_COMPILER .. "\"")
        if ROS_FS_ENABLED then
            add_defines("FS_ENABLE=1")
        end
        add_defines("LICENSE=\"" .. (get_config("license") or "MIT") .. "\"")
        add_defines("COPYRIGHT=\"" ..
                    (get_config("copyright") or "Copyright (c) 2026 zgwit Ltd") .. "\"")
        if opts.defines then
            add_defines(opts.defines)
        end
        add_files(opts.files or { "app_main.c" })
        add_includedirs(ROS_INCLUDEDIRS)
        if opts.includedirs then
            add_includedirs(opts.includedirs)
        end
        -- xmake run 默认在可执行文件目录启动；应用按工程根目录读写 ./files 等数据目录
        set_rundir(opts.rundir or os.projectdir())
        -- 内核 + 组件 + 驱动 + 平台层（沿用对象目标依赖，保证链接顺序）
        local skip = opts.skip_deps or {}
        for _, dep in ipairs(ROS_OBJ_HOST) do
            if not skip[dep] then
                add_deps(dep)
            end
        end
        add_deps("plat-board-pc")
        for _, dep in ipairs(opts.deps or {}) do
            add_deps(dep)
        end
        ros_host_links()
        ros_enable_mapfile()
    target_end()
end

-- 可烧录固件目标：框架对象 + 板级对象 + 应用对象
function ros_firmware(name, opts)
    target(name)
        set_kind("binary")
        set_toolchains(get_config("stm32_toolchain") or "arm-none-eabi-gcc")
        set_languages("c99")
        set_warnings("all")
        set_optimize("smallest")
        set_strip("none")
        add_cflags("-Wextra", "-Wshadow", "-Wformat=2", { force = true })
        add_includedirs(ROS_INCLUDEDIRS)
        if ROS_FS_ENABLED then
            add_defines("FS_ENABLE=1")
        end
        if opts.includedirs then
            add_includedirs(opts.includedirs)
        end
        if opts.defines then
            add_defines(opts.defines)
        end
        ros_trace_defines()
        for _, flag in ipairs(ros_cpuflags()) do
            add_cflags(flag, { force = true })
            add_asflags(flag, { force = true })
            add_ldflags(flag, { force = true })
        end
        add_cflags("-ffunction-sections", "-fdata-sections", { force = true })
        add_cflags("-g", { force = true })
        if family == "f1" then
            add_cflags("-Os", { force = true })
        end
        ros_enable_mapfile()
        for _, dep in ipairs(opts.deps or {}) do
            add_deps(dep)
        end
        if opts.ldflags then
            add_ldflags(opts.ldflags, { force = true })
        end
        if opts.after_load then
            on_load(opts.after_load)
        end
        ros_fw_objcopy({ ota = true, ota_compress = opts.ota_compress })
    target_end()
end

-- Bootloader：只链接板级启动/元数据，不依赖内核
function ros_bootloader(name, opts)
    target(name)
        set_kind("binary")
        set_toolchains(get_config("stm32_toolchain") or "arm-none-eabi-gcc")
        set_languages("c99")
        set_warnings("all")
        set_optimize("smallest")
        set_strip("none")
        add_cflags("-g", { force = true })
        ros_enable_mapfile()
        add_defines(opts.defines or {})
        for _, flag in ipairs(ros_cpuflags()) do
            add_cflags(flag, { force = true })
            add_asflags(flag, { force = true })
            add_ldflags(flag, { force = true })
        end
        add_cflags("-ffreestanding", "-ffunction-sections", "-fdata-sections", { force = true })
        for _, dep in ipairs(opts.deps or {}) do
            add_deps(dep)
        end
        add_includedirs(opts.includedirs or {})
        add_ldflags(opts.ldflags, { force = true })
        ros_fw_objcopy()
    target_end()
end

-- ============================================================================
-- 引入各目录（顺序：基础库 -> 组件 -> 模块 -> 平台 -> PC 板级 -> 应用 -> 固件板级）
-- ============================================================================

-- 每个一级分组都有自己的 xmake.lua，负责向下引入其二级模块；
-- 内核分组先引入，保证 ros-rtos 在 ROS_OBJ_HOST 中排在前面。
includes("src/kernel")
for _, dir in ipairs(os.dirs("src/*")) do
    if path.basename(dir) ~= "kernel" then
        includes(dir)
    end
end

-- ============================================================================
-- 聚合静态库（放在 apps 之前定义：应用只依赖这一个库 + 板级入口）
--   ros-lib-pc     主机：内核 + 组件 + 驱动 + 平台层（无 main）
--   ros-lib-stm32  STM32：同上，裁剪由各目录 xmake.lua 负责
-- ============================================================================

if not is_plat("cross") then

    target("ros-lib-pc")
        set_kind("static")
        set_toolchains("gcc")
        set_languages("c99")
        set_warnings("all")
        add_cflags("-Wextra", "-Wshadow", "-Wformat=2", { force = true })
        ros_host_defines()
        -- 与 ros-roshell 主机配置保持一致，避免同一份源码两套语义
        add_defines("RS_MATH_ENABLE=1")
        -- 复用子目录对象目标：各目标已用 ros_exclude_tests() 排除测试，
        -- 且 plat-pc 已排除 pc_shell.c / pc_main.c；避免重复编译。
        for _, dep in ipairs(ROS_OBJ_HOST) do
            add_deps(dep)
        end
        add_includedirs(ROS_INCLUDEDIRS)
    target_end()

else

    target("ros-lib-stm32")
        set_kind("static")
        set_toolchains(get_config("stm32_toolchain") or "arm-none-eabi-gcc")
        set_languages("c99")
        set_warnings("all")
        set_optimize("smallest")
        add_cflags("-Wextra", "-Wshadow", "-Wformat=2", { force = true })
        add_cflags("-g", { force = true })
        ros_cross_defines()
        ros_cross_flags()
        if family == "f1" then
            add_defines("STM32F10X_MD", "HSE_VALUE=8000000")
        end
        if ROS_HAL_ROOT ~= "" then
            add_defines("USE_HAL_DRIVER", chip, "ROS_TRACE_CLOCK_HZ=168000000")
        end
        -- 复用子目录对象目标：net/http/mqtt 的平台裁剪、板级文件排除、
        -- stm32_os.c 的 HAL 条件编译、测试排除均由各自 xmake.lua 负责。
        for _, dep in ipairs(ROS_OBJ_CROSS) do
            add_deps(dep)
        end
        add_includedirs(ROS_INCLUDEDIRS)
        set_basename("ros-stm32-" .. family)

        on_load(function (target)
            if (get_config("cube_hal_dir") or "") == "" then
                cprint("${yellow}[ros-lib-stm32] 未指定 --cube_hal_dir：" ..
                       "已跳过依赖 STM32Cube HAL 的外设平台层${clear}")
            end
            cprint("${dim}[ros-lib-stm32] family=%s, toolchain=%s, kind=static${clear}",
                   family, get_config("stm32_toolchain") or "arm-none-eabi-gcc")
            if (get_config("sdk") or "") == "" then
                cprint("${yellow}[ros-lib-stm32] 未指定 --sdk/--bin，xmake 无法定位交叉工具链。${clear}")
            end
        end)
    target_end()

end

-- ============================================================================
-- 引入应用目录（可执行程序 / 应用对象 / 固件）
-- ============================================================================

for _, dir in ipairs(os.dirs("apps/*")) do
    includes(dir)
end
