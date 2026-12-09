#ifndef RS_CONFIG_H
#define RS_CONFIG_H

/*
 * roshell_config.h - roshell 编译期配置
 *
 * 集中存放资源上限、缓冲区尺寸，可独立包含。
 * roshell.h 首部包含本文件；内部模块头经 roshell.h 间接获得这些宏。
 * 默认配置面向 20K RAM 设备（规格 §7）。
 *
 * 功能（表达式/变量/扩展注册）始终启用；内置数学函数由
 * RS_MATH_ENABLE 控制（默认关闭，关闭时不依赖 libm）。
 */

/* ------------------------------ 版本 ------------------------------ */

/* roshell 版本（semver），由版本信息模块与 ver 命令显示 */
#ifndef ROSHELL_VERSION
#define ROSHELL_VERSION   "1.0.0"
#endif

/* ------------------------------ 缓冲区 ------------------------------ */
#ifndef RS_LINE_MAX
#define RS_LINE_MAX      128U    /* 单行最大字节数（含结尾 0） */
#endif
#ifndef RS_TOKEN_MAX
#define RS_TOKEN_MAX     48U     /* 单行最多 token 数（含 EOF） */
#endif
#ifndef RS_SCRIPT_MAX
#define RS_SCRIPT_MAX    4096U   /* 脚本源文本最大字节数（内存源） */
#endif
#ifndef RS_LINE_SRC_MAX
#define RS_LINE_SRC_MAX  256U    /* 按行源（文件/流）最大行数 */
#endif
#ifndef RS_SHELL_RX_MAX
#define RS_SHELL_RX_MAX  2048U   /* 会话接收环形缓冲字节数：
                                  * 至少容纳一个 YMODEM-1K 包（1029B）+ 余量，
                                  * 否则 rz/sz 期间喂入的字节会被丢弃 */
#endif
#ifndef RS_SHELL_PRIO
#define RS_SHELL_PRIO    4U      /* 会话输入任务优先级（0 最高） */
#endif
#ifndef RS_SHELL_STACK
#if defined(ROS_STM32_F1)
#define RS_SHELL_STACK   2048U   /* 输入任务栈字节数（F1 堆小，取较小值） */
#else
#define RS_SHELL_STACK   4096U   /* 输入任务栈字节数（ls 递归 + 嵌套扫描需要余量） */
#endif
#endif
#ifndef RS_CWD_MAX
#define RS_CWD_MAX       128U    /* 会话当前工作目录缓冲长度 */
#endif

/* ------------------------------ 结构上限 ------------------------------ */
#ifndef RS_BLOCK_DEPTH
#define RS_BLOCK_DEPTH   8U      /* 块嵌套深度（块帧栈层数） */
#endif
#ifndef RS_FUNC_MAX
#define RS_FUNC_MAX      32U     /* 单脚本函数数 */
#endif
#ifndef RS_FUNC_ARGS_MAX
#define RS_FUNC_ARGS_MAX 8U      /* 单函数参数数 */
#endif
#ifndef RS_CALL_DEPTH
#define RS_CALL_DEPTH    4U      /* 调用嵌套深度 */
#endif
#ifndef RS_FOR_ITEMS_MAX
#define RS_FOR_ITEMS_MAX 16U     /* for 列表项数 */
#endif

/* ------------------------------ 变量 / 字符串 ------------------------------ */
#ifndef RS_VAR_MAX
#define RS_VAR_MAX       16U     /* 每执行单元变量数 */
#endif
#ifndef RS_VAR_NAME_MAX
#define RS_VAR_NAME_MAX  17U     /* 变量名最大长度（不含 $，含 0） */
#endif
#ifndef RS_STR_MAX
#define RS_STR_MAX       48U     /* 字符串值最大长度（含 0） */
#endif
#ifndef RS_NAME_MAX
#define RS_NAME_MAX      17U     /* 函数名最大长度（含 0） */
#endif

/* ------------------------------ 数学库 ------------------------------ */
/*
 * RS_MATH_ENABLE = 1：启用内置数学函数
 *     floor/ceil/round/sqrt/sin/cos/tan/asin/acos/atan/exp/log/log10/
 *     pow/atan2（依赖 libm，需链接 -lm）；
 * RS_MATH_ENABLE = 0（默认）：不注册上述函数，构建时无需数学库；
 *     abs/min/max 用纯 C 实现，始终可用。
 */
#ifndef RS_MATH_ENABLE
#define RS_MATH_ENABLE   0
#endif

/* ------------------------------ 扩展注册 ------------------------------ */
/* 全局扩展函数 / 常量注册表容量（EXPR；EXPR=0 时表被裁剪） */
#ifndef RS_EXT_FUNC_MAX
#define RS_EXT_FUNC_MAX  8U      /* rs_func_register 注册函数数 */
#endif
#ifndef RS_EXT_CONST_MAX
#define RS_EXT_CONST_MAX 8U      /* rs_const_register 注册常量数 */
#endif

/* ------------------------------ 会话 ------------------------------ */

#endif /* RS_CONFIG_H */
