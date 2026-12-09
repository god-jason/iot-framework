/*
 * boot_ota.h - OTA 升级检测、应用与串口接收（F1/F4 共用）
 *
 * OTA 区格式见 src/storage/fota/fota.h，功能开关见 boot_config.h。
 * 具体 Flash 擦写由 src/platforms/stm32<family>/board_flash.c 实现。
 */

#ifndef BOOT_OTA_H
#define BOOT_OTA_H

#include "boot_meta.h"
#include "boot_config.h"

/*
 * 检测 OTA 区包头并升级（每次启动调用）：
 *   1  升级完成（OTA 区已清空）
 *   0  OTA 区没有有效升级包，或负载校验失败（已忽略），可继续正常启动
 *  -1  升级失败（APP 可能已被破坏），应停留在 Bootloader 等待串口 OTA
 */
int boot_ota_apply(boot_state_t *s);

/*
 * 串口 OTA：接收上位机写入的升级包并写入 OTA 区（BOOT_UART_UPDATE=1 时可用）。
 * 校验成功后复位（由下次启动检测包头并升级）；失败返回调用者。
 */
#if BOOT_UART_UPDATE
void boot_ota_update(void);
#endif

#endif /* BOOT_OTA_H */
