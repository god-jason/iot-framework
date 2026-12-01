/*
 * app_cmd.c - STM32F407VET6 应用的命令注册
 *
 * “统一注册”的落点：组件命令全部在这里登记（除 roshell 自带的内建命令），
 * 应用/模块命令也在本文件。各组件实现里不再有隐式注册。
 *
 * 命令来源：
 *   cfg                       Flash 配置项读写（config_cmd_register）
 *   date                      系统时间（datetime_cmd_register）
 *   ls/cat/put/run/...        文件系统（fs_cmd_register）
 *   gpio                      引脚配置/读写（gpio_cmd_register）
 *   ping                      网络连通性（net_cmd_register）
 *   fan/encoder/motor/servo/stepper
 *                             执行器命令，实例由各自 *_cmd_add() 登记
 *   ml307/sim/ntp/http/net/mqtt
 *                             4G 模组演示命令（app_ml307_register）
 *   master / bigpub           平台接入与大数据量发布（app_master_register）
 *
 * 先注册命令再初始化文件系统：FS 挂载/自检较慢，这样 Shell 在文件系统
 * 就绪前就能使用 cfg/date/gpio/ml307 等命令。
 */

#include "app_cmd.h"
#include "app_gateway.h"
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
#include "app_ml307.h"
#include "app_master.h"
#include "app_crcbench.h"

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

    /* 采集网关：先注册 JSON loader，命令里 gw load 才能生效 */
    (void)app_gateway_init();
    (void)gateway_cmd_register();            /* gw status/load/poll/report */

    /* 应用模块命令 */
    app_ml307_register();               /* ml307/sim/ntp/http/net/mqtt */
    app_master_register();              /* master / bigpub */
    (void)app_crcbench_register();      /* crcbench */
}
