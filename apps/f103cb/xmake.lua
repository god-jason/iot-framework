-- apps/f103cb/xmake.lua - F103CB + ML307 应用、固件与 Bootloader
--
-- 目标命名：app-* 应用对象、app-fw-* 可烧录固件（-boot 后缀是 Bootloader）。
if is_plat("cross") and ROS_FAMILY == "f1" then
    -- 版本信息：默认取 apps 子目录名，--project_name / --project_version 可强制覆盖
    local project = get_config("project_name") or ""
    if project == "" then project = "f103cb" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "stm32f1"

    local app_dir = path.join(ROS_ROOT, "apps/f103cb")
    local board_dir = path.join(ROS_ROOT, "platforms/stm32f1")
    local dfp_inc = ROS_DFP_INC or ""
    local cmsis_inc = ROS_CMSIS_INC or ""
    local incs = { app_dir, board_dir }
    if dfp_inc ~= "" then table.insert(incs, dfp_inc) end
    if cmsis_inc ~= "" then table.insert(incs, cmsis_inc) end

    -- 精简固件：不编译 roshell / 文件系统 / shell 命令 / 终端
    -- （app_cmd.c、app_term.c 不参与）；app_ml307.c / app_gateway.c 只保留初始化
    ros_object("app-f103cb", {
        scope = "none",
        files = { "app_main.c", "app_uart.c", "app_device.c",
                  "app_config.c", "app_master.c", "app_modbus.c",
                  "app_ml307.c", "app_gateway.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "STM32F10X_MD", "HSE_VALUE=8000000",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
        includedirs = incs,
        deps = { "ros-command" },
    })

    -- 可烧录固件：框架对象（内核+组件+驱动+第三方+平台）+ 板级对象 + 应用对象
    -- ML307 初始化需要 AT / net / mod-ml307；文件系统（fs/mfs/littlefs/rofs）、
    -- shell、MQTT/HTTP 均不链接
    local skip_deps = {
        ["ros-roshell"] = true,
        ["ros-fs"] = true, ["ros-mfs"] = true, ["vendor-littlefs"] = true,
        ["ros-rofs"] = true,
        ["ros-mqtt"] = true,
        ["ros-http"] = true,
    }
    local fw_deps = { "plat-board-f103cb", "app-f103cb" }
    for _, dep in ipairs(ROS_OBJ_CROSS) do
        if not skip_deps[dep] then table.insert(fw_deps, dep) end
    end

    ros_firmware("app-fw-f103cb", {
        deps = fw_deps,
        defines = { "ROS_STM32_F1", "STM32F10X_MD",
                    "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles",
            "-T" .. path.join(app_dir, "stm32f103cb.ld"),
            "--specs=nano.specs",
            "-Wl,--gc-sections",
        },
        after_load = function (target)
            if dfp_inc == "" or cmsis_inc == "" then
                cprint("${yellow}[app-fw-f103cb] 未找到 Keil STM32F1xx_DFP 或 CMSIS pack，" ..
                       "请用 --dfp_inc / --cmsis_inc 指定头文件目录${clear}")
            else
                cprint("${dim}[app-fw-f103cb] DFP: " .. dfp_inc .. "${clear}")
                cprint("${dim}[app-fw-f103cb] CMSIS: " .. cmsis_inc .. "${clear}")
            end
        end,
    })

    -- Bootloader 固件（不依赖内核与 libc：boot_mem.c 提供最小实现）
    ros_bootloader("app-fw-f103cb-boot", {
        deps = { "plat-boot-f103cb", "ros-fkv" },
        defines = { "STM32F10X_MD", "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles", "-nostdlib",
            "-Wl,--defsym=BOOT_FLASH_LEN=0x2000",    -- Bootloader 8KB
            "-Wl,--defsym=BOOT_RAM_LEN=0x5000",      -- SRAM 20KB
            "-T" .. path.join(app_dir, "bootloader.ld"),
            "-Wl,--gc-sections",
        },
    })
end
