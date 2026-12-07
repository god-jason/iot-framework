/*
 * app_main.c - STM32F407VET6 开发板 ML307(4G) 功能演示入口
 *
 * 由板级 main 创建为 app 任务，依次完成：
 *   1. app_config_init()     内部 Flash 配置加载/保存
 *   2. app_device_init()     LED / 风扇 / 步进 / 心跳任务
 *   3. app_cmd_register()    命令统一注册（cfg/gpio/fs/ml307/master）
 *   4. app_fs_init()         SPI Flash + MFS 文件系统
 *   5. app_term_init()       UART1 极简终端（src/command terminal）
 *
 * 命令先于文件系统注册：FS 初始化可能较慢，先保证命令可用。
 * 命令注册见 app_cmd.c；各功能实现见 app_config.c / app_device.c /
 * app_fs.c / app_master.c。
 *
 * 注意：F407 的 USART2 走 Cube HAL 轮询收字节（at 引擎已适配），
 *       PA2/PA3 与 PWM 编号 2/3 冲突，接模组时这两路 PWM 不可用。
 */

#include "app.h"
#include "ros.h"
#include "board.h"
#include "version.h"
#include "app_config.h"
#include "app_device.h"
#include "app_fs.h"
#include "app_cmd.h"
#include "app_term.h"
#include "mem.h"

/* 内核内存池：大小取 xmake 中的 ROS_MEM_HEAP_SIZE（F4 默认 64KB） */
#ifndef ROS_MEM_HEAP_SIZE
#define ROS_MEM_HEAP_SIZE (64U * 1024U)
#endif
static uint64_t s_mem_pool[(ROS_MEM_HEAP_SIZE + 7U) / 8U];

void app_main(void *arg)
{
    (void)arg;

    (void)mem_init(s_mem_pool, sizeof(s_mem_pool));

    version_print();

    /* 内部 Flash 配置：加载（或默认）并记录本次启动 */
    (void)app_config_init();

    app_device_init();

    /* 命令统一注册：cfg / gpio / fs / ml307 / master 全在 app_cmd.c。
     * 放在 FS 初始化之前，终端在文件系统就绪前即可用这些命令。 */
    app_cmd_register();

    ros_puts("ml307 demo app ready: type 'help' for commands\r\n");

    (void)app_fs_init();

    /* UART1 极简终端（board_trace_start 已初始化 115200 8N1） */
    if (app_term_init(board_uart1()) != 0) {
        ros_puts("app: term init failed\r\n");
    }
}
