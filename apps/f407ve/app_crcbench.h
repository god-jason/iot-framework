#ifndef APP_CRCBENCH_H
#define APP_CRCBENCH_H

/*
 * app_crcbench.h - CRC32 性能对比命令（crcbench）
 *
 * 对比纯软件逐位、256 项查表、STM32F4 硬件 CRC 三种实现的耗时。
 */

#ifdef __cplusplus
extern "C" {
#endif

int app_crcbench_register(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_CRCBENCH_H */
