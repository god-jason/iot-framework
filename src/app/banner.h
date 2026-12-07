#ifndef BANNER_H
#define BANNER_H

/*
 * banner.h - 启动 banner
 *
 * 开机时打印产品标识（ASCII 艺术字 "Robotos"），
 * 典型调用顺序：banner_print() -> version_print()。
 * 输出走 ros_printf（与 version_print 一致，可在板级/调试串口看到）。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 打印启动 banner（多行，末尾带一个空行） */
void banner_print(void);

#ifdef __cplusplus
}
#endif

#endif /* BANNER_H */
