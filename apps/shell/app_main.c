/*
 * app_main.c - PC 平台交互示例（terminal 命令行）
 *
 * 本文件实现 app_main()，由 platforms/pc/pc_main.c 创建为独立任务。
 * 终端走 apps/shell/app_term.c（与 f103rc 结构一致）：打开 uart0
 * （PC 映射 stdin/stdout）并在独立任务里跑 terminal_tick。
 * 不再依赖 roshell：无 hello 口令，上电即可输入命令。
 *
 * 网关：uart1..uart5 为 TCP 模拟串口（65501..65505）；app_gateway_init()
 * 会先拉起本机 Modbus 从站模拟器，再启动采集任务持续轮询，并做一次
 * 启动自检（PASS/FAIL 打印后不停机）。
 *
 * 额外创建两个测试任务，用于验证 ps / state 的统计：
 *   cpu_load : 每轮把模拟时间推进 3 tick 再睡 15 tick → CPU 约 25%
 *   mem_load : 逐秒 +512B 再逐秒 -512B（每块持有 1s）→ ps 可见
 *
 * 本目标定义了 ROS_PC_REAL_TIME：模拟时间跟随墙钟，1 tick ≈ 1ms 真实时间，
 * 因此上面说的"秒"就是现实中的秒。
 *
 * 交互测试：
 *   xmake r app-shell
 *   > help
 *   > ps
 *   > state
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
#include "app_modbus.h"
#include "app_term.h"
#include "modbus_protocol.h"
#include "version.h"
#include "pc.h"

/* ------------------------------ 测试任务 ------------------------------ */

static hal_uart_t s_uart;                 /* uart0：shell 控制台 */

static ros_task_t s_cpu_task;
static uint8_t    s_cpu_stack[1024];

static ros_task_t s_mem_task;
static uint8_t    s_mem_stack[1024];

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

/*
 * CPU 负载：模拟端的时间只在 idle 里推进，所以这里用 ros_tick_increment()
 * 代表"本任务忙了 3 个 tick"，再真实睡眠 15 tick，占用约 25%。
 * 上板时换成一个真实的忙等/计算循环即可，统计口径一致。
 */
static void cpu_load_entry(void *arg)
{
    (void)arg;

    for (;;) {
        ros_tick_increment(3U);
        ros_sleep_ms(15U);
    }
}

/* 内存负载：持有 2KB 两秒，然后释放两秒，循环往复 */
static void mem_load_entry(void *arg)
{
    void *blocks[4];
    int i;

    (void)arg;

    for (;;) {
        for (i = 0; i < 4; i++) {
            blocks[i] = ros_mem_malloc(512U);
            ros_sleep_ms(1000U);
        }
        for (i = 0; i < 4; i++) {
            ros_mem_free(blocks[i]);
            blocks[i] = NULL;
            ros_sleep_ms(1000U);
        }
        ros_sleep_ms(2000U);
    }
}

void app_main(void *arg)
{
    (void)arg;

    /* 交互演示：模拟时间跟随墙钟（1 tick ≈ 1ms），
     * 否则 PC 空闲会把 tick 瞬间推进，采集周期会失真 */
    ros_pc_set_real_time(true);

    /* 日志默认等级取 xmake 中指定的 LOG_LEVEL（apps/shell 为 0 = DEBUG） */
    log_set_level(LOG_LEVEL);

    version_print();

    app_cmd_register();                 /* 命令统一注册（app_cmd.c） */
    /* 文件系统：以当前工作目录为 VFS 根（./gw/links.json 等直接可编辑） */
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

    (void)ros_task_create(&s_cpu_task, "cpu_load", 3U, cpu_load_entry, NULL,
                          s_cpu_stack, sizeof(s_cpu_stack));
    (void)ros_task_create(&s_mem_task, "mem_load", 5U, mem_load_entry, NULL,
                          s_mem_stack, sizeof(s_mem_stack));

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
}
