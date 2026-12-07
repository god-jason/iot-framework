/*
 * app_main.c - PC 平台交互示例（terminal 命令行）
 *
 * 本文件实现 app_main()，由 platforms/pc/pc_main.c 创建为独立任务。
 * 终端走 apps/shell/app_term.c（与 f103rc 结构一致）：打开 uart0
 * （PC 映射 stdin/stdout）并在独立任务里跑 terminal_tick。
 * 不再依赖 roshell：无 hello 口令，上电即可输入命令。
 *
 * 网关：uart1..uart5 为 TCP 模拟串口（65501..65505）；app_gateway_init()
 * 启动采集任务持续轮询。需要从站时先运行 files/modbus_slave.py。
 *
 * 平台接入：app_master_start() 按 app_config 中的 master 参数连接 IoT-DMP，
 * app 任务循环调用 app_master_tick() 维持连接；master 上线后，
 * gateway_uplink 的周期上报（$thing/<device_id>/property/report）真正发出。
 *
 * 本目标定义了 ROS_PC_REAL_TIME：模拟时间跟随墙钟，1 tick ≈ 1ms 真实时间。
 *
 * 交互测试：
 *   xmake r app-shell
 *   > help
 *   > ps
 *   > echo hello
 *   > gpio mode PA5 out
 *   > fan 0 speed 60%
 *   > ping 127.0.0.1 count 4
 *   > exit           （结束进程）
 */

#include "hal.h"
#include "fan.h"
#include "ros.h"
#include "common.h"
#include "app.h"
#include "app_cmd.h"
#include "app_config.h"
#include "app_fs.h"
#include "app_gateway.h"
#include "app_master.h"
#include "app_modbus.h"
#include "app_term.h"
#include "modbus_protocol.h"
#include "version.h"
#include "pc.h"
#include "mem.h"

/* 内核内存池：应用启动时交给 src/mem 管理 */
#define APP_MEM_POOL_SIZE   (2U * 1024U * 1024U)
static uint64_t s_mem_pool[(APP_MEM_POOL_SIZE + 7U) / 8U];

/* ------------------------------ 硬件演示 ------------------------------ */

static hal_uart_t s_uart;                 /* uart0：shell 控制台 */

/* 演示用 PWM 通道：由应用准备句柄，风扇实例直接使用 */
static hal_pwm_t s_demo_pwm[2];

/* 演示用风扇：把 PWM 通道包装成 fan 实例，fan 命令里用 fan 0 / fan 1 操作 */
static fan_t     s_demo_fan[2];
static fan_ops_t s_demo_fan_ops[2];

static int demo_fan_duty(void *ctx, uint16_t duty)
{
    hal_pwm_t *pwm = (hal_pwm_t *)ctx;

    return (hal_pwm_set_duty(pwm, (uint32_t)duty * 10U) == HAL_OK) ? 0 : -1;
}

void app_main(void *arg)
{
    (void)arg;

    /* 先绑定内核内存池，之后所有 ros_mem_* 分配都来自这里 */
    (void)mem_init(s_mem_pool, sizeof(s_mem_pool));

    /* 交互演示：模拟时间跟随墙钟（1 tick ≈ 1ms），
     * 否则 PC 空闲会把 tick 瞬间推进，采集周期会失真 */
    ros_pc_set_real_time(true);

    /* 日志默认等级取 xmake 中指定的 LOG_LEVEL（apps/shell 为 0 = DEBUG） */
    log_set_level(LOG_LEVEL);

    version_print();

    app_cmd_register();                 /* 命令统一注册（app_cmd.c） */
    /* 文件系统：把 ./files 挂载为 VFS 根（配置、网关 JSON 都在这里） */
    (void)app_fs_init(NULL);

    /* Modbus：先加载配置，再初始化从站并注册 modbus 协议 */
    (void)app_config_init();
    app_modbus_init();
    (void)modbus_protocol_register();

    /* 采集网关：内部先启动本机 Modbus 从站模拟器（65501），
     * 再启动网关服务，采集任务随之持续轮询 */
    (void)app_gateway_init();

    /* 准备两路 PWM 演示通道（PC 平台为模拟实现），并包装成风扇实例 */
    {
        hal_pwm_config_t pcfg = {
            .id = 0U,
            .channel = 1U,
            .frequency = 1000U,
            .duty = 5000U,
            .polarity = HAL_PWM_POLARITY_HIGH
        };
        uint32_t i;

        for (i = 0U; i < 2U; i++) {
            pcfg.channel = (uint8_t)(i + 1U);
            pcfg.id = (uint8_t)i;
            if (hal_pwm_init(&s_demo_pwm[i], &pcfg) != HAL_OK) {
                continue;
            }

            /* 同一个 PWM 通道再包装成风扇实例（fan_init 会注册 fan 命令） */
            s_demo_fan_ops[i].set_duty = demo_fan_duty;
            s_demo_fan_ops[i].ctx = &s_demo_pwm[i];
            (void)fan_init(&s_demo_fan[i], &s_demo_fan_ops[i]);
        }
    }

    /* 终端：uart0（PC 映射 stdin/stdout），shell 与网关互不占用 */
    {
        hal_uart_config_t ucfg;

        memset(&ucfg, 0, sizeof(ucfg));
        ucfg.baudrate     = 115200U;
        ucfg.word_length  = HAL_UART_WORD_8BIT;
        ucfg.parity       = HAL_UART_PARITY_NONE;
        ucfg.stop_bits    = HAL_UART_STOP_1;
        ucfg.flow_control = HAL_UART_FLOW_NONE;
        ucfg.mode         = HAL_UART_MODE_TX_RX;
        ucfg.id           = 0U;             /* uart0 → stdin/stdout */

        if (hal_uart_init(&s_uart, &ucfg) != HAL_OK ||
            app_term_init(&s_uart) != 0) {
            ros_printf("term: init failed\n");
            app_set_exit_code(1);
            return;
        }
    }

    /* 平台接入：master 上线后 gateway_uplink 的周期上报才会真正发出 */
    if (app_master_start() != 0) {
        ros_printf("master: connect failed, uplink data kept dirty\n");
    }

    /* app 任务兼作平台收发循环：master_* 需在同一任务上下文调用；
     * 任务保持存活，ps 里也能看到文件系统/终端等初始化期的堆占用 */
    for (;;) {
        (void)app_master_tick(200U);
        ros_sleep_ms(10U);
    }
}
