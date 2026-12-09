/*
 * app_main.c - PC 平台交互示例（terminal 命令行）
 *
 * 本文件实现 app_main()，由 src/platforms/pc/pc_main.c 创建为独立任务。
 * 终端走 src/common/common/command/terminal_default：打开 uart0（PC 映射 stdin/stdout），
 * 由 app 主循环调用 terminal_default_tick()，不再单独创建任务。
 * 不再依赖 roshell：无 hello 口令，上电即可输入命令。
 *
 * 网关：uart1..uart5 为 TCP 模拟串口（65501..65505）；gateway_start()
 * 启动采集任务持续轮询。需要从站时先运行 files/modbus_slave.py。
 *
 * 平台接入：master_init(NULL) 后由 app 任务循环调用 master_tick()；
 * 连接失败/掉线由 master 内部按 1s→2s→…→30s 退避自动重连，
 * 上线后 gateway_uplink 的周期上报才会真正发出。
 * Modbus 从站由 modbus_server_default_tick() 在同一个循环里驱动。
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
#include "ros.h"
#include "common.h"
#include "app.h"
#include "command.h"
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
#include "gateway_cmd.h"
#include "config.h"
#include "config_vfs.h"
#include "master_config.h"
#include "modbus_server_config.h"
#include "fs_pc.h"
#include "gateway.h"
#include "master.h"
#include "modbus_server_default.h"
#include "net.h"
#include "config_modbus.h"
#include "terminal_default.h"
#include "uart_stream.h"
#include "modbus_protocol.h"
#include "banner.h"
#include "version.h"
#include "pc.h"
#include "ros_mem.h"

/* 内核内存池：应用启动时交给 src/rtos/mem 管理 */
#define APP_MEM_POOL_SIZE   (2U * 1024U * 1024U)
static uint64_t s_mem_pool[(APP_MEM_POOL_SIZE + 7U) / 8U];

static hal_uart_t s_uart;                 /* uart0：shell 控制台 */
static uart_stream_t s_term_stream;       /* uart0 -> stream，交给 terminal_default */

/* 配置：绑定 VFS JSON 后端并注册配置类型 */
static int app_config_init(void)
{
    (void)config_vfs_init(NULL);

    CFG_REGISTER(MODBUS_SERVER_CFG_KEY, modbus_server_cfg_t, 0x0000U);
    CFG_REGISTER(MASTER_CFG_KEY, master_cfg_t, 0x0100U);
    return 0;
}

/* ------------------------------ 命令注册 ------------------------------ */

static int cmd_quit(cmd_ctx_t *ctx, const char *args)
{
    (void)args;
    fs_pc_deinit();
    cmd_printf(ctx, "bye\n");
    ros_stop();
    return 0;
}

static const cmd_t s_quit_def = {
    "quit", "stop the shell demo", cmd_quit, NULL, NULL, NULL, NULL
};

/* 全部 shell 命令在此集中注册；各组件不再隐式注册 */
static void app_register_commands(void)
{
    /* 通用组件命令 */
    (void)config_cmd_register();        /* cfg */
    (void)datetime_cmd_register();      /* date */
    (void)fs_cmd_register();            /* ls/cat/put/... */
    (void)gpio_cmd_register();          /* gpio */
    (void)net_cmd_register();           /* ping */

    /* 执行器命令（实例通过 *_cmd_add 登记，命令本身先注册好） */
    fan_cmd_register();                 /* fan */
    encoder_cmd_register();             /* encoder */
    motor_cmd_register();               /* motor */
    servo_cmd_register();               /* servo */
    stepper_cmd_register();             /* stepper */

    /* 采集网关调试命令 */
    (void)gateway_cmd_register();       /* gw status/load/poll/report */

    /* 应用自有命令 */
    (void)cmd_register(&s_quit_def);    /* quit */
}

/* Modbus RTU 从站：按配置打开串口，并把配置项映射到保持寄存器 */
static void app_modbus_init(void)
{
    modbus_server_t *srv;
    modbus_reg_range_t range = {0};

    if (modbus_server_default_init() != 0) {
        LOG_ERROR("modbus", "rtu server init failed");
        return;
    }
    srv = modbus_server_default_instance();
    if (srv == NULL) {
        return;
    }

    /* 整段保持寄存器（0..65534）交给配置映射回调 */
    range.type = MODBUS_REG_HOLDING;
    range.addr = 0U;
    range.qty = 0xFFFFU;
    range.read_cb = config_modbus_read_regs;
    range.write_cb = config_modbus_write_regs;
    if (modbus_server_register_range(srv, &range) != 0) {
        LOG_ERROR("modbus", "register cfg range failed");
        return;
    }

    LOG_INFO("modbus", "rtu slave running (uart%u addr=%u)",
          (unsigned)modbus_server_default_config()->uart,
          (unsigned)modbus_server_address(srv));
}

void app_main(void *arg)
{
    (void)arg;

    /* 先绑定内核内存池，之后所有 ros_mem_* 分配都来自这里 */
    (void)ros_mem_init(s_mem_pool, sizeof(s_mem_pool));

    /* 交互演示：模拟时间跟随墙钟（1 tick ≈ 1ms），
     * 否则 PC 空闲会把 tick 瞬间推进，采集周期会失真 */
    ros_pc_set_real_time(true);

    /* 日志默认等级取 xmake 中指定的 LOG_LEVEL（apps/shell 为 0 = DEBUG） */
    log_set_level(LOG_LEVEL);

    banner_print();
    version_print();

    app_register_commands();            /* 命令统一注册（本文件） */
    /* 文件系统：把 ./files 挂载为 VFS 根（配置、网关 JSON 都在这里） */
    (void)fs_pc_init(NULL);

    /* Modbus：先加载配置，再初始化从站并注册 modbus 协议 */
    (void)app_config_init();
    app_modbus_init();
    (void)modbus_protocol_register();

    /* 采集网关：内部先启动本机 Modbus 从站模拟器（65501），
     * 再启动网关服务，采集任务随之持续轮询 */
    /* 采集网关：内部加载配置并创建采集任务 */
    if (gateway_start() != GATEWAY_OK) {
        ros_printf("gateway: start failed\n");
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

        /* 打开串口流后交给终端：终端本身不直接访问 UART */
        if (hal_uart_init(&s_uart, &ucfg) != HAL_OK ||
            uart_stream_attach(&s_term_stream, &s_uart, 3000U) != 0 ||
            terminal_default_init((stream_t *)&s_term_stream) != 0) {
            ros_printf("term: init failed\n");
            app_set_exit_code(1);
            return;
        }
    }

    /* 平台接入：只保存回调/配置，首连与断线重连都在 master_tick() 里完成
     * （连上后 gateway_uplink 的周期上报才会真正发出） */
    (void)net_init();
    (void)master_init(NULL);

    /* app 任务兼作平台收发循环：master_* 需在同一任务上下文调用；
     * 任务保持存活，ps 里也能看到文件系统/终端等初始化期的堆占用 */
    for (;;) {
        /* Modbus 从站：收包/处理/应答（本循环驱动，不再另建任务） */
        modbus_server_default_tick();
        /* 平台收发：心跳/下行/重连 */
        master_tick();
        /* 终端：读输入、执行命令、驱动异步 job */
        terminal_default_tick();
        
        ros_sleep_ms(1U);
    }
}
