/*
 * gw_config.h - 网关容量与默认参数（编译期可覆盖）
 *
 * 模型属性/轮询器、主站下的设备、设备值表都由 vec_t / map_t 动态管理，
 * 这里只保留"静态后端数组"与"协议缓冲区"需要的上限。
 */

#ifndef GW_CONFIG_H
#define GW_CONFIG_H

/* ============================== 容量 ============================== */

#ifndef GW_MAX_LINKS
#define GW_MAX_LINKS      8U      /* 主站上限（link 静态后端数组按主站下标） */
#endif
#ifndef GW_MAX_REGS
#define GW_MAX_REGS       64U     /* 单次读取寄存器上限（Modbus 协议上限 125） */
#endif
#ifndef GW_MAX_POINTS
#define GW_MAX_POINTS     64U     /* 单次上报/批量处理上限 */
#endif

/* ============================== 文本长度 ============================== */

#define GW_ID_MAX         32U     /* 主站/设备/模型 id */
#define GW_KEY_MAX        24U     /* 属性 key */
#define GW_NAME_MAX       40U     /* 名称 / 主机名 */
#define GW_UART_MAX       8U      /* 串口名（uart2） */
#define GW_PATH_MAX       96U     /* mfs 路径 */
#define GW_ADU_MAX        300U    /* Modbus ADU 上限 */

/* ============================== 默认参数 ============================== */

#define GW_DEFAULT_DIR    "/gw"
#define GW_DEFAULT_PERIOD 5000U   /* 默认采集周期 ms */
#define GW_DEFAULT_REPORT 60000U  /* 默认上报周期 ms */
#define GW_DEFAULT_TIMEOUT 500U   /* 单事务超时 ms */
#define GW_REPORT_MAX_POINTS 20U  /* 单帧最多点数 */

#ifndef GW_JSON_MAX
#define GW_JSON_MAX       4096U   /* 单个 JSON 文件读取上限 */
#endif

#endif /* GW_CONFIG_H */
