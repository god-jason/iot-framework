#ifndef APP_ML307_H
#define APP_ML307_H

/*
 * app_ml307.h - STM32F103CBT6 的 ML307(4G) 模组初始化
 *
 * 仅建立 AT 引擎、完成模组握手、激活 PDP 并注册 net 后端；
 * 演示/测试命令已移除，业务侧在初始化成功后自行调用 ml307/net 接口。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化 ML307（幂等）。成功返回 0，失败返回 -1 */
int app_ml307_init(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_ML307_H */
