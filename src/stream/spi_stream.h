/*
 * spi_stream.h - SPI 字节流（hal_spi 适配）
 *
 * 把一路 SPI 设备包装成 stream_t：
 *   - 写：hal_spi_transmit（阻塞到发完或超时）；
 *   - 读：hal_spi_receive（阻塞到收满 len 或超时）；
 *   - 片选：由 hal_spi_dev_t 的 cs 引脚描述，读写前后自动拉低/拉高。
 *
 * 注意：SPI 是"一次事务一把片选"的语义。若上层需要"命令+数据"在同一次
 * 片选内完成（如寄存器读），请先用 spi_stream_dev() 拿到 hal_spi_dev_t，
 * 再用 hal_spi_dev_select/transfer/deselect 自行组合。
 *
 * 两种用法：
 *   1) spi_stream_open()   由本对象初始化/反初始化 SPI 控制器；
 *   2) spi_stream_attach() 嵌入板级已有的 hal_spi_t。
 */

#ifndef SPI_STREAM_H
#define SPI_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "hal_spi.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t      base;       /* 必须是第一个成员（便于强转） */
    hal_spi_dev_t dev;        /* handle + cs + timeout_ms */
    hal_spi_t     owned;      /* spi_stream_open 时使用 */
    bool          owns;       /* close 时是否 hal_spi_deinit */
    bool          opened;
} spi_stream_t;

/*
 * 初始化 SPI 并绑定；cs 为片选引脚（HAL_PIN(0,0) 表示不控制片选），
 * timeout_ms 为单次收发的最大等待时间。
 * 返回 0 成功；-1 参数非法或 hal_spi_init 失败。
 */
int  spi_stream_open(spi_stream_t *ss, const hal_spi_config_t *cfg, uint16_t cs,
                     uint32_t timeout_ms);

/* 嵌入已初始化的 SPI 控制器（不接管所有权，close 只解绑） */
int  spi_stream_attach(spi_stream_t *ss, hal_spi_t *spi, uint16_t cs,
                       uint32_t timeout_ms);

void spi_stream_set_timeout(spi_stream_t *ss, uint32_t timeout_ms);

bool spi_stream_opened(const spi_stream_t *ss);

/* 关闭（可重复调用）；外部嵌入的控制器只解绑 */
void spi_stream_close(spi_stream_t *ss);

/* 取 stream_t 接口 */
stream_t *spi_stream_io(spi_stream_t *ss);

/* 取底层设备描述（自行控制片选/事务时使用） */
hal_spi_dev_t *spi_stream_dev(spi_stream_t *ss);

#ifdef __cplusplus
}
#endif

#endif /* SPI_STREAM_H */
