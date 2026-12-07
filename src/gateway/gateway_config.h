/*
 * gateway_config.h - 网关容量与默认参数（编译期可覆盖）
 *
 * 模型属性/轮询器、主站下的设备、设备值表都由 vec_t / map_t 动态管理，
 * 这里只保留"静态后端数组"与"协议缓冲区"需要的上限。
 */

#ifndef GATEWAY_CONFIG_H
#define GATEWAY_CONFIG_H

/* ============================== 容量 ============================== */

#ifndef GATEWAY_MAX_LINKS
#define GATEWAY_MAX_LINKS      8U      /* 主站上限（link 静态后端数组按主站下标） */
#endif
#ifndef GATEWAY_MAX_DEVICES
#define GATEWAY_MAX_DEVICES    16U     /* 单次配置可加载的设备上限 */
#endif
#ifndef GATEWAY_MAX_REGS
#define GATEWAY_MAX_REGS       64U     /* 单次读取寄存器上限（Modbus 协议上限 125） */
#endif
/* 自动合并 poller 时允许的地址空隙（寄存器个数）：
 * 两个属性地址相差 <= GAP 且合并后不超过 GATEWAY_MAX_REGS 就共用一个读请求 */
#ifndef GATEWAY_POLLER_GAP
#define GATEWAY_POLLER_GAP 8U
#endif

#ifndef GATEWAY_MAX_POINTS
#define GATEWAY_MAX_POINTS     64U     /* 单次上报/批量处理上限 */
#endif

/* ============================== 文本长度 ============================== */

#define GATEWAY_ID_MAX         32U     /* 主站/设备/模型 id */
#define GATEWAY_KEY_MAX        24U     /* 属性 key */
#define GATEWAY_NAME_MAX       40U     /* 名称 / 主机名 */
#define GATEWAY_UART_MAX       8U      /* 串口名（uart2） */
#define GATEWAY_PATH_MAX       96U     /* 配置目录路径长度 */
#define GATEWAY_ADU_MAX        300U    /* Modbus ADU 上限 */

/* ============================== 默认参数 ============================== */

#define GATEWAY_DEFAULT_DIR    "/gw"
#define GATEWAY_DEFAULT_PERIOD 1000U   /* 默认采集周期 ms */
#define GATEWAY_DEFAULT_REPORT 60000U  /* 默认上报周期 ms */
#define GATEWAY_DEFAULT_TIMEOUT 500U   /* 单事务超时 ms */
#define GATEWAY_REPORT_MAX_POINTS 20U  /* 单帧最多点数 */

#ifndef GATEWAY_JSON_MAX
#define GATEWAY_JSON_MAX       4096U   /* 单个 JSON 文件读取上限 */
#endif

/* ============================== 配置键 ============================== */

/* links / devices 以 link_t[] / device_t[] 的二进制块存于 config */
#define GATEWAY_CFG_KEY_LINKS    "gw.links"
#define GATEWAY_CFG_KEY_DEVICES  "gw.devices"
/* 物模型以 JSON 文本存于 gw.model<product_id>，如 gw.model1 */
#define GATEWAY_CFG_KEY_MODEL    "gw.model%s"

#endif /* GATEWAY_CONFIG_H */
