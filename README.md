# robotos

面向 MCU 的轻量实时内核 + 硬件抽象 + 机器人/物联网组件库。

以 STM32 为主要目标，同时支持 PC 模拟与 AVR。对象默认可完全静态分配，内核零动态内存；
也提供可选的 `ros_*_create()` / `ros_*_destroy()` 动态对象接口，按需选择。
同一份业务代码可在 Windows 上确定性回归，再平移到单片机运行。

---

## 特性

| 分类 | 说明 |
| --- | --- |
| 实时内核 | 固定优先级抢占 + 同优先级时间片；信号量、互斥量（优先级继承）、定长队列、流式缓冲、变长消息队列、事件组、任务通知、软件定时器（默认独立 timer 任务）、运行时统计 |
| 默认零动态内存 | TCB、栈、队列缓冲、定时器可由调用者提供，启动后内存占用可静态核算；另有可选的动态创建接口 |
| 硬件抽象 | 30 个外设接口头（GPIO/UART/SPI/I2C/CAN/ADC/DAC/PWM/编码器/DMA/Flash/RTC/USB/ETH…） |
| 多平台 | PC 模拟（Fiber/ucontext）、STM32F1/F4/H7、AVR |
| 器件驱动 | 50 个传感器/显示/存储/无线/识别类驱动 |
| 网络 | `src/net`（BSD/lwIP 原始接口 + 流式接口）、`src/http`、`src/mqtt`；模组后端 `modules/ml307` |
| 机器人控制 | 运动学、里程计、轨迹规划（梯形/S 曲线）、串级闭环、姿态融合、EKF 定位、栅格建图、A*/D* 导航、安全状态机 |
| 运维 | 参数表、异步日志、Modbus、上位机/CAN 协议、Bootloader 与 FOTA |
| 测试 | 与实现同目录的单元测试，断言数随构建配置变化，以 CI 输出为准 |

---

## 目录结构

```
robotos/
├── src/
│   ├── rtos/       实时内核（ros_*），实现与测试同目录
│   ├── hal/        硬件抽象接口（hal_*，30 个头，仅头文件）
│   └── <模块>/     业务/算法组件（net / http / mqtt / mfs 等 40+ 个）
├── drivers/        器件驱动（50 个）
├── modules/        模组后端（ml307：net 原始接口 + 原生 HTTP/MQTT）
├── platforms/      pc / stm32 / avr 平台实现
│   ├── pc/         PC 平台与示例入口
│   ├── stm32/      STM32 共用层（启动流程、Boot、内存/移植）
│   ├── stm32f1/    F1 外设 HAL + F103CB 板级/固件/Bootloader
│   └── stm32f4/    F4 外设 HAL + F407VE 板级/固件/Bootloader
├── vendor/         cjson、tlsf、arena
├── docs/           设计文档
└── xmake.lua       构建脚本
```

---

## 快速开始

### 环境

- [xmake](https://xmake.io/) 2.7+
- 主机：gcc（Windows 建议 TDM-GCC / MinGW-w64）
- 交叉编译：`arm-none-eabi-gcc`

### 构建与运行

```bash
# 单元测试
xmake build ros-test
xmake run ros-test

# 综合示例：日志 + LED
xmake build ros-demo
xmake run ros-demo

# 主机静态库（供外部工程集成）
xmake build ros-lib-pc
```

所有可执行目标（含 STM32 固件）在链接时都会生成 map 文件，与 ELF/EXE 同目录：
主机为 `.../ros-test.exe.map`，STM32 为 `.../ros-fw-f407ve.map`（ELF 无扩展名）。
STM32 固件 ELF 同时带 DWARF 调试信息（`-g`），可直接解析源码行号与局部变量。

### 崩溃回溯

`ros_crash` 会把 PC/LR/SP、异常栈帧和 256 字节栈快照写入 `.noinit`。把串口输出的
崩溃文本交给脚本即可得到函数名、源码行与疑似调用栈：

```bash
python tools/crash_decode.py --elf build/cross/arm/release/ros-fw-f407ve crash.txt
# 或直接管道输入
type crash.txt | python tools/crash_decode.py --elf build/cross/arm/release/ros-fw-f407ve
```

脚本自动调用 `arm-none-eabi-addr2line` / `nm`；工具不在 PATH 时用
`--addr2line <路径>` 指定。地址也可手工解析：

```
arm-none-eabi-addr2line -e ros-fw-f407ve -f -C 0x0800xxxx
```

### 目标一览

命名规则：`ros-<角色>-<名称>`。

| 目标 | 类型 | 说明 |
| --- | --- | --- |
| `ros-lib-pc` | static | 主机聚合库（内核 + 组件 + 驱动 + 第三方 + PC 平台层） |
| `ros-lib-stm32` | static | STM32 交叉聚合库（同上，按 family 裁剪） |
| `ros-test` | binary | 单元测试入口（汇总各模块 `*_test.c`） |
| `ros-demo` / `ros-shell` / `ros-timing` | binary | 主机示例程序 |
| `ros-fw-f103cb` / `ros-fw-f407ve` | binary | 可烧录固件（elf/hex/bin/ota） |
| `ros-fw-f103cb-boot` / `ros-fw-f407ve-boot` | binary | Bootloader 固件 |
| `ros-src-*` | object | 组件（`src/<name>`，`ros-src-roshell` 为脚本引擎） |
| `ros-vendor-*` / `ros-module-*` | object | 第三方库 / 外设模块 |
| `ros-src-rtos` / `ros-drivers` | object | 内核 / 驱动 |
| `ros-platform-*` | object | 平台层（pc / stm32f1 / stm32f4 / stm32h7 / avr） |
| `ros-plat-*` | object | 板级（入口 + board_*.c + 启动文件） |
| `ros-boot-*` | object | Bootloader 板级对象 |
| `ros-hal-stm32f4` | object | Cube HAL 子集 |

---

## 最小示例

```c
#include "ros.h"

static ros_task_t s_task;
static uint8_t    s_stack[2048];

static void blink(void *arg)
{
    (void)arg;
    for (;;) {
        /* 业务逻辑 */
        ros_sleep_ms(500);
    }
}

int main(void)
{
    ros_init();
    ros_task_create(&s_task, "blink", 3, blink, NULL,
                    s_stack, sizeof(s_stack));
    ros_sched_start();      /* 通常不返回 */
    return 0;
}
```

### 同步原语

```c
static ros_sem_t   s_sem;
static ros_mutex_t s_mutex;
static ros_queue_t s_queue;
static uint8_t     s_qbuf[8 * sizeof(int)];

ros_sem_init(&s_sem, 0);
ros_sem_take(&s_sem, ROS_TIMEOUT_FOREVER);

ros_mutex_lock(&s_mutex, 100);
ros_mutex_unlock(&s_mutex);

ros_queue_init(&s_queue, s_qbuf, sizeof(int), 8);
ros_queue_send(&s_queue, &value, 0);
ros_queue_recv(&s_queue, &value, ROS_TIMEOUT_FOREVER);
```

### 中断中唤醒任务

```c
void USART1_IRQHandler(void)
{
    bool need_yield = false;
    ros_sem_give_from_isr(&s_sem, &need_yield);
    /* 内核已自动请求 PendSV，无需手动切换 */
}
```

### 外设访问

```c
hal_gpio_config_t cfg = {
    .mode = HAL_GPIO_MODE_OUTPUT,
    .output = HAL_GPIO_OUTPUT_PP,
    .pull = HAL_GPIO_NOPULL,
    .speed = HAL_GPIO_SPEED_LOW,
    .alternate = 0,
    .initial_level = HAL_GPIO_LOW,
};
hal_gpio_init(HAL_PIN(0, 13), &cfg);
hal_gpio_write(HAL_PIN(0, 13), HAL_GPIO_HIGH);
```

---

## 机器人控制链路

```
传感器 → perception / encoder / imu
       → odometry → localization(EKF)
       → navigation(A*/D*) → trajectory(梯形/S曲线)
       → drive(位置环+速度环) → motor / servo / stepper
       → HAL PWM/GPIO/TIM
       （safety 全程监控急停/限位/过流）
```

| 环节 | 组件 |
| --- | --- |
| 运动学 | `src/kinematics`（差速/阿克曼/两连杆臂） |
| 里程计 | `src/odometry` |
| 轨迹 | `src/trajectory`（梯形、S 曲线、多轴插补） |
| 姿态 | `src/imu`（Mahony） |
| 定位 | `src/localization`（EKF） |
| 感知 | `src/perception` |
| 建图/导航 | `src/mapping`、`src/navigation` |
| 安全 | `src/safety` |
| 任务编排 | `src/action`、`planner`、`executor`、`behavior` |

---

## STM32 交叉编译

```bash
# 仅构建内核+组件静态库
xmake f -p cross --stm32_family=f1 --sdk=<工具链根目录> --bin=<根目录>/bin -c
xmake build ros-lib-stm32

# 带 Cube HAL 与外设平台层
xmake f -p cross --stm32_family=f1 --cube_hal_dir=<STM32CubeF1 路径> -c
xmake build ros-lib-stm32

# 可烧录固件（F1 / 128KB Flash）
xmake f -p cross --stm32_family=f1 \
        --dfp_inc=<STM32F1xx_DFP>/Device/Include \
        --cmsis_inc=<CMSIS>/Core/Include -c
xmake build ros-fw-f103cb
# Bootloader：xmake build ros-fw-f103cb-boot
```

`stm32_family` 支持 `f1` / `f4` / `h7`。
固件目标产出 `.elf` / `.hex` / `.bin` 到 `build` 对应目录。

---

## 测试

```bash
xmake build ros-test && xmake run ros-test
```

- 测试文件与实现同目录，命名 `*_test.c`，入口统一为 `void ut_xxx(void)`；
- `ros-test` 汇总调用全部套件；
- 断言宏在 `src/common/test.h`：`TF_CHECK` / `TF_CHECK_INT` / `TF_CHECK_STR` / `TF_CHECK_NEAR` / `TF_CHECK_MEM`。

---

## 设计约定

| 约定 | 说明 |
| --- | --- |
| 返回码 | 内核与 HAL 统一返回 `int`：0 成功，负值为错误码 |
| 默认静态分配 | 对象可由调用者提供；需要运行期增减时使用 `ros_*_create()` / `ros_*_destroy()` |
| 命名前缀 | 内核 `ros_`、HAL `hal_`、组件用模块名前缀 |
| tick 回绕 | 时间比较统一使用 `ROS_TICK_AFTER/BEFORE` |
| ISR 限制 | 中断内禁止阻塞 API，只能使用 `*_from_isr` |
| 裁剪 | 内核开关 `src/rtos/ros_config.h`；外设由平台按需实现，未实现返回 `HAL_NOT_SUPPORTED` |

---

## 文档

- [产品设计文档](docs/设计.md)：架构、模块职责、控制链路、构建部署、已知限制与规划。
- 各模块的接口语义以头文件注释为准（中文详细注释）。

---

## 已知限制

1. `navigation`、`motion`、`mapping` 为单实例静态工作区，非线程安全；
2. `stepper_move` 为阻塞式发脉冲，高频场景建议改用定时器驱动；
3. `planner` 同一时刻只执行一个计划，优先级字段尚未参与调度；
4. 软件定时器回调默认在专用 `timer` 任务执行（`ROS_USE_TIMER_TASK=0` 可退回 tick 上下文）；
5. STM32 端 tickless 仍为 WFI 占位，未按低功耗定时器补偿 tick；
6. 电机驱动 IC（TB6612/A4988/TMC 系列）尚未内置，需自行适配 HAL。

---

## 许可证

本项目采用 [MIT License](LICENSE)。

`vendor/` 下的第三方代码遵循其各自文件中的许可证，不适用本项目的 MIT 协议。
