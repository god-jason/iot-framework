#ifndef ROS_IO_H

#define ROS_IO_H

/*
 * ros_io.h - 默认 stdio 的解析与 stdio 风格薄封装
 *
 * 字节流抽象（stream_t）与其读写/格式化实现见 src/io/stream/stream.h/.c；
 * 本模块只负责"当前任务的 stdio 是哪一条流"：
 *   任务绑定 → 全局默认（平台在 ros_init 中初始化）→ 内置 null io。
 *
 * 兼容接口 ros_putchar / ros_puts / ros_printf / ros_getchar / ros_gets /
 * ros_scanf 都是 ros_stdio() 的薄封装，实现转发到 stream_*。
 */

#include <stdint.h>
#include <stdarg.h>

#include "ros_err.h"      /* 状态码 */

#ifdef __cplusplus
extern "C" {
#endif

/* 字节流抽象（read/write/close + user）与缓冲区上限定义在 src/io/stream/stream.h */
#include "stream.h"

/*
 * 平台默认 stdio 工厂：PC 为 stdin/stdout，STM32 为 UART1。
 * 由平台层实现，供 ros_io_platform_init() 注册为默认 stdio。
 */
stream_t *ros_io_platform_default(void);

/*
 * 平台 stdio 初始化：由 ros_init() 调用（弱符号）。
 * 平台层在此把默认 stdio 设为 PC 标准输入输出或 UART1；
 * 未实现时默认 stdio 保持为空（null io：丢弃输出、无输入）。
 */
void ros_io_platform_init(void);

/* 注册 / 查询全局默认 stdio（io 为 NULL 表示恢复为空） */
void ros_io_set_default(stream_t *io);
stream_t *ros_io_default(void);

/* 当前任务绑定的 stdio；未绑定或无任务上下文时返回默认 stdio */
stream_t *ros_stdio(void);

/*
 * 绑定当前任务的 stdio（io 为 NULL 表示恢复默认）。
 * 无任务上下文（调度器未启动 / 中断）时返回 -1。
 */
int ros_stdio_set(stream_t *io);

/* 丢弃输入输出（/dev/null）：write 返回 len，read 返回 0，close 返回 0 */
stream_t *ros_io_null(void);

/*
 * 全局 IO 串行锁：跨任务串行化共享总线/外设访问（如网关 Modbus 链路），
 * 同一任务内可重入（按持有深度计数），无任务上下文时为空操作。
 */
void ros_io_lock(void);
void ros_io_unlock(void);

/* ============================== stdio 风格封装 ============================== */
/*
 * 与标准 stdio 对应，固定使用 ros_stdio()（当前任务 stdio，未绑定则默认）。
 * 需要指定流的场景请直接用 stream_*(stream_t*, ...)。
 */

/* 输出 1 字节 */
static inline int ros_putchar(int c)
{
    return stream_putchar(ros_stdio(), c);
}

/* 输出字符串并追加换行 */
static inline int ros_puts(const char *s)
{
    return stream_println(ros_stdio(), s);
}

/* 格式化输出（变参：实现见 ros_io.c，转发 stream_vprintf） */
int ros_printf(const char *fmt, ...);

/* 读 1 字节，无数据时等待 */
static inline int ros_getchar(void)
{
    return stream_getchar(ros_stdio());
}

/*
 * 读一行（去掉 CR/LF），返回长度。
 * 宏形式：容量由 stream_gets 用 sizeof(buf) 推导，仅适用于数组缓冲；
 * 指针缓冲请直接调用 stream_gets_cap(ros_stdio(), buf, cap)。
 */
#define ros_gets(buf) stream_gets(ros_stdio(), (buf))

/* 支持 %d %u %x %s %c %%（实现见 ros_io.c，转发 stream_vscanf） */
int ros_scanf(const char *fmt, ...);

#ifdef __cplusplus
}
#endif

#endif /* ROS_IO_H */
