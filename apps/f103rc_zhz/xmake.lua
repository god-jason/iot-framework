-- apps/f103rc_zhz/xmake.lua - STM32F103RC 温控器（移植 lhz-stm8 核心功能）
--
-- 目标命名：app-* 应用对象、app-fw-* 可烧录固件（-boot 后缀是 Bootloader）。
if is_plat("cross") and ROS_FAMILY == "f1" then
    local project = get_config("project_name") or ""
    if project == "" then project = "f103rc_zhz" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "stm32f1"

    local app_dir = path.join(ROS_ROOT, "apps/f103rc_zhz")
    local board_dir = path.join(ROS_ROOT, "src/platforms/stm32f1")
    local dfp_inc = ROS_DFP_INC or ""
    local cmsis_inc = ROS_CMSIS_INC or ""
    local incs = { app_dir, board_dir }
    if dfp_inc ~= "" then table.insert(incs, dfp_inc) end
    if cmsis_inc ~= "" then table.insert(incs, cmsis_inc) end

    -- 温控器应用：配置/状态、NTC、显示按键、GUI、串口、板级输出
    ros_object("app-f103rc_zhz", {
        scope = "none",
        files = { "app_main.c", "app_uart.c", "app_cfg.c", "app_device.c",
                  "app_relay.c", "app_sensor.c", "app_display_key.c", "app_gui.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "STM32F10X_HD", "HSE_VALUE=8000000",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
        includedirs = incs,
        deps = { "ros-command" },
    })

    -- 可烧录固件：框架对象（内核+组件+驱动+第三方+平台）+ 板级对象 + 应用对象
    local skip_deps = {
        ["ros-roshell"] = true,
        ["ros-fs"] = true, ["ros-mfs"] = true,
        ["ros-rofs"] = true,
        ["ros-mqtt"] = true,
        ["ros-http"] = true,
    }
    local fw_deps = { "plat-board-f103rc", "app-f103rc_zhz" }
    for _, dep in ipairs(ROS_OBJ_CROSS) do
        if not skip_deps[dep] then table.insert(fw_deps, dep) end
    end

    ros_firmware("app-fw-f103rc_zhz", {
        deps = fw_deps,
        defines = { "ROS_STM32_F1", "STM32F10X_HD",
                    "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles",
            "-T" .. path.join(app_dir, "stm32f103rc.ld"),
            "--specs=nano.specs",
            "-Wl,--gc-sections",
        },
        after_load = function (target)
            if dfp_inc == "" or cmsis_inc == "" then
                cprint("${yellow}[app-fw-f103rc_zhz] 未找到 Keil STM32F1xx_DFP 或 CMSIS pack，" ..
                       "请用 --dfp_inc / --cmsis_inc 指定头文件目录${clear}")
            else
                cprint("${dim}[app-fw-f103rc_zhz] DFP: " .. dfp_inc .. "${clear}")
                cprint("${dim}[app-fw-f103rc_zhz] CMSIS: " .. cmsis_inc .. "${clear}")
            end
        end,
    })

    -- Bootloader 固件（板上已有，用于升级时重新烧写）
    ros_bootloader("app-fw-f103rc_zhz-boot", {
        deps = { "plat-boot-f103rc", "ros-fkv" },
        defines = { "STM32F10X_HD", "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles", "-nostdlib",
            "-Wl,--defsym=BOOT_FLASH_LEN=0x2000",
            "-Wl,--defsym=BOOT_RAM_LEN=0xC000",
            "-T" .. path.join(app_dir, "bootloader.ld"),
            "-Wl,--gc-sections",
        },
    })
end
