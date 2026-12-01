-- apps/f407ve/xmake.lua - F407VE + ML307 应用、固件与 Bootloader
--
-- 目标命名：app-* 应用对象、app-fw-* 可烧录固件（-boot 后缀是 Bootloader）。
if is_plat("cross") and ROS_FAMILY == "f4" then
    -- 版本信息：默认取 apps 子目录名，--project_name / --project_version 可强制覆盖
    local project = get_config("project_name") or ""
    if project == "" then project = "f407ve" end
    local version = get_config("project_version") or ""
    if version == "" then version = "1.0.0" end
    local platform = ROS_PLATFORM_NAME or "stm32f4"

    local app_dir = path.join(ROS_ROOT, "apps/f407ve")
    local board_dir = path.join(ROS_ROOT, "platforms/stm32f4")
    local chip = ROS_CHIP or ""
    local incs = { app_dir, board_dir,
                   path.join(ROS_ROOT, "drivers/w25qxx") }
    local cmsis_dev = (ROS_HAL_DRV ~= "")
        and path.join(ROS_HAL_DRV, "CMSIS", "Device", "ST", "STM32F4xx", "Include") or ""
    if ROS_HAL_INC ~= "" then table.insert(incs, ROS_HAL_INC) end
    if cmsis_dev ~= "" then table.insert(incs, cmsis_dev) end
    if ROS_CMSIS_INC ~= "" then table.insert(incs, ROS_CMSIS_INC) end

    local hal_ok = (ROS_HAL_SRC ~= "" and os.isdir(ROS_HAL_SRC))

    ros_object("app-f407ve", {
        scope = "none",
        files = { "app_main.c", "app_cmd.c", "app_config.c", "app_device.c",
                  "app_fs.c", "app_ml307.c", "app_master.c", "app_term.c",
                  "app_gateway.c",
                  path.join(ROS_ROOT, "src/app/version.c") },
        defines = { "USE_HAL_DRIVER", ROS_CHIP, "HSE_VALUE=8000000",
                    "PROJECT=\"" .. project .. "\"",
                    "VERSION=\"" .. version .. "\"",
                    "PLATFORM=\"" .. platform .. "\"" },
        includedirs = incs,
        deps = { "ros-command" },
    })

    -- 可烧录固件：框架对象（内核+组件+HAL 子集+平台）+ 板级对象 + 应用对象
    -- 精简：终端固件不链接 roshell（fs 已改用 cmd_ctx_t.cwd）与 ymodem（未注册）
    local skip_deps = {
        ["ros-roshell"] = true,
        ["ros-ymodem"] = true,
    }
    local fw_deps = { "plat-board-f407ve", "app-f407ve" }
    for _, dep in ipairs(ROS_OBJ_CROSS) do
        if not skip_deps[dep] then table.insert(fw_deps, dep) end
    end

    ros_firmware("app-fw-f407ve", {
        deps = fw_deps,
        -- F4 默认开启 BOOT_OTA_DEFLATE（见 bootloader/boot_config.h），.ota 用 raw deflate 打包
        ota_compress = true,
        defines = { "ROS_STM32_F4", "USE_HAL_DRIVER", ROS_CHIP,
                    "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles",
            "-T" .. path.join(app_dir, "stm32f407ve.ld"),
            "--specs=nano.specs",
            "-Wl,--gc-sections",
            "-lm",
        },
        after_load = function (target)
            if not hal_ok then
                cprint("${yellow}[app-fw-f407ve] 未找到 Cube HAL 源码，请用 " ..
                       "--cube_hal_dir=<.../STM32F4xx_HAL_Driver> 指定${clear}")
            end
            cprint("${dim}[app-fw-f407ve] chip=" .. chip .. "${clear}")
        end,
    })

    -- Bootloader 固件（不依赖内核与 libc）
    ros_bootloader("app-fw-f407ve-boot", {
        deps = { "plat-boot-f407ve", "ros-fkv" },
        defines = { ROS_CHIP, "HSE_VALUE=8000000" },
        includedirs = incs,
        ldflags = {
            "-nostartfiles", "-nostdlib",
            "-Wl,--defsym=BOOT_FLASH_LEN=0x4000",    -- Bootloader 16KB
            "-Wl,--defsym=BOOT_RAM_LEN=0x20000",     -- SRAM 128KB
            "-T" .. path.join(app_dir, "bootloader.ld"),
            "-Wl,--gc-sections",
        },
    })
end
