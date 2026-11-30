/*
 * iic_stream.h - I2C 字节流（hal_i2c 适配）
 *
 * 把"一路 I2C 从机"包装成 stream_t：
 *   - 写：hal_i2c_master_transmit（主机 → 从机）；
 *   - 读：hal_i2c_master_receive（从机 → 主机）；
 *   - 地址：绑定在对象里，读写不需要每次传。
 *
 * 注意：I2C 常见"先写寄存器地址再读数据"的复合事务，用 stream_read/write
 * 两次调用会分别产生 START/STOP。需要无缝的复合事务时，用
 * iic_stream_handle() 取到 hal_i2c_t* + iic_stream_addr() 后自行调用
 * hal_i2c_mem_read / hal_i2c_master_transfer。
 *
 * 两种用法：
 *   1) iic_stream_open()   由本对象初始化/反初始化 I2C 控制器；
 *   2) iic_stream_attach() 嵌入板级已有的 hal_i2c_t。
 */

#ifndef IIC_STREAM_H
#define IIC_STREAM_H

#include <stdint.h>
#include <stdbool.h>

#include "stream.h"
#include "hal_i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    stream_t   base;          /* 必须是第一个成员（便于强转） */
    hal_i2c_t *i2c;           /* 指向的控制器（自有或外部嵌入） */
    hal_i2c_t  owned;         /* iic_stream_open 时使用 */
    bool       owns;          /* close 时是否 hal_i2c_deinit */
    uint16_t   addr;          /* 从机地址（按 address_mode 解释） */
    uint32_t   timeout_ms;    /* 单次事务的最大等待时间 */
    bool       opened;
} iic_stream_t;

/* 初始化 I2C 并绑定从机地址；timeout_ms 为单次事务超时 */
int  iic_stream_open(iic_stream_t *is, const hal_i2c_config_t *cfg,
                     uint16_t addr, uint32_t timeout_ms);

/* 嵌入已初始化的 I2C 控制器（不接管所有权，close 只解绑） */
int  iic_stream_attach(iic_stream_t *is, hal_i2c_t *i2c, uint16_t addr,
                       uint32_t timeout_ms);

/* 运行时切换从机地址（多设备共用一条总线时） */
void iic_stream_set_addr(iic_stream_t *is, uint16_t addr);
void iic_stream_set_timeout(iic_stream_t *is, uint32_t timeout_ms);

bool iic_stream_opened(const iic_stream_t *is);

/* 关闭（可重复调用）；外部嵌入的控制器只解绑 */
void iic_stream_close(iic_stream_t *is);

/* 取 stream_t 接口 */
stream_t *iic_stream_io(iic_stream_t *is);

/* 取底层控制器与当前地址（复合事务时使用） */
hal_i2c_t *iic_stream_handle(iic_stream_t *is);
uint16_t   iic_stream_addr(const iic_stream_t *is);

#ifdef __cplusplus
}
#endif

#endif /* IIC_STREAM_H */
