/*
 * app_cmd.c - PC 交互示例（ros-shell）的命令注册
 *
 * “统一注册”的落点：组件命令全部在这里登记（除 roshell 自带的内建命令），
 * 应用/模块命令也在本文件。各组件实现里不再有隐式注册。
 *
 * 命令来源：
 *   cfg                       配置项读写（config_cmd_register）
 *   date                      系统时间（datetime_cmd_register）
 *   ls/cat/put/run/...        文件系统（fs_cmd_register）
 *   gpio                      引脚配置/读写（gpio_cmd_register）
 *   ping                      网络连通性（net_cmd_register）
 *   fan/encoder/motor/servo/stepper
 *                             执行器命令，实例由各自 *_cmd_add() 登记
 *   master [host] [port] [seconds]
 *                             平台接入（app_master_register）
 *   quit                      结束进程，先卸载文件系统再 ros_stop
 */

#include "app_cmd.h"
#include "roshell_cmd.h"
#include "config_cmd.h"
#include "datetime_cmd.h"
#include "fs_cmd.h"
#include "gpio_cmd.h"
#include "net_cmd.h"
#include "fan_cmd.h"
#include "encoder_cmd.h"
#include "motor_cmd.h"
#include "servo_cmd.h"
#include "stepper_cmd.h"
#include "ymodem_cmd.h"
#include "gateway_cmd.h"
#include "app_master.h"
#include "app_fs.h"
#include "app_gateway.h"
#include "ros.h"
#include "common.h"

static int cmd_quit(roshell_t *rs, int argc, char **argv,
                    const rs_args_parsed_t *parsed, void *user)
{
    (void)rs;
    (void)argc;
    (void)argv;
    (void)parsed;
    (void)user;
    app_fs_deinit();
    ros_puts("bye");
    ros_stop();
    return 0;
}

static const rs_cmd_t s_quit_def = {
    "quit", "stop the shell demo", NULL, NULL,
    NULL, 0U, cmd_quit, NULL, NULL, NULL, NULL
};

void app_cmd_register(void)
{
    /* 通用组件命令 */
    (void)config_cmd_register();        /* cfg */
    (void)datetime_cmd_register();      /* date */
    (void)fs_cmd_register();            /* ls/cat/put/run/... */
    (void)gpio_cmd_register();          /* gpio */
    (void)net_cmd_register();           /* ping */

    /* 执行器命令（实例通过 *_cmd_add 登记，命令本身先注册好） */
    fan_cmd_register();                 /* fan */
    encoder_cmd_register();             /* encoder */
    motor_cmd_register();               /* motor */
    servo_cmd_register();               /* servo */
    stepper_cmd_register();             /* stepper */

    /* 传输命令 */
    (void)ymodem_cmd_register();        /* rz / sz */

    /* 采集网关 */
    (void)gateway_cmd_register();            /* gw status/load/poll/report */
    (void)app_gateway_register();            /* gws start/stop/status/sim */

    /* 应用模块命令 */
    app_master_register();              /* master */

    /* 应用自有命令 */
    (void)rs_cmd_register(&s_quit_def);
}
