/*
 * boot_config.h - Bootloader 编译期功能开关（F1/F4 共用）
 *
 * 默认按 MCU 系列自动选择，可在 partition.h 或构建命令行用 -D 覆盖。
 */

#ifndef BOOT_CONFIG_H
#define BOOT_CONFIG_H

/*
 * BOOT_UART_UPDATE：是否支持串口 OTA 升级
 *   1 = 开机等待 'R'，经 UART1 接收升级包写入 OTA 区
 *   0 = 关闭串口升级（默认），只检测 OTA 区已有的包头
 */
#ifndef BOOT_UART_UPDATE
#define BOOT_UART_UPDATE    0
#endif

/*
 * BOOT_OTA_DEFLATE：OTA 升级包是否支持 RAW DEFLATE 压缩
 *   1 = 流式解压到 APP 区（需要 32KB 回退窗口 + 约 0.8KB Huffman 表）
 *   0 = 仅接受原始镜像，压缩包会被拒绝并停留在 Bootloader 等待重发
 *
 * F1（Cortex-M3，20KB SRAM / 8KB Bootloader Flash）放不下 32KB 解压窗口，
 * 默认关闭；F4 等大 RAM 系列默认开启。
 */
#ifndef BOOT_OTA_DEFLATE
#if defined(STM32F10X_LD) || defined(STM32F10X_MD) || \
    defined(STM32F10X_HD) || defined(STM32F10X_CL) || \
    defined(STM32F10X_XL)
#define BOOT_OTA_DEFLATE    0
#else
#define BOOT_OTA_DEFLATE    1
#endif
#endif

#endif /* BOOT_CONFIG_H */
