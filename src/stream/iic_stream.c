/*
 * iic_stream.c - I2C 字节流（hal_i2c 适配）
 *
 * 每次 stream_read/stream_write 视为一次独立总线事务（START..STOP），
 * 地址取自对象内保存的从机地址。
 */

#include "iic_stream.h"

#include "hal_def.h"
#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int is_read(stream_t *s, void *buf, uint32_t len)
{
    iic_stream_t *is = (iic_stream_t *)s;
    int rc;

    if (is == NULL || !is->opened || is->i2c == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    rc = hal_i2c_master_receive(is->i2c, is->addr, (uint8_t *)buf, (size_t)len,
                                is->timeout_ms);
    if (rc == HAL_OK) {
        return (int)len;
    }
    return (rc == HAL_TIMEOUT) ? 0 : -1;    /* 超时 / NAK：本轮无数据 */
}

static int is_write(stream_t *s, const void *buf, uint32_t len)
{
    iic_stream_t *is = (iic_stream_t *)s;
    int rc;

    if (is == NULL || !is->opened || is->i2c == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    rc = hal_i2c_master_transmit(is->i2c, is->addr, (const uint8_t *)buf,
                                 (size_t)len, is->timeout_ms);
    return (rc == HAL_OK) ? (int)len : -1;
}

static int is_close_cb(stream_t *s)
{
    iic_stream_close((iic_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void is_bind(iic_stream_t *is, hal_i2c_t *i2c, uint16_t addr,
                    uint32_t timeout_ms, bool owns)
{
    is->i2c = i2c;
    is->addr = addr;
    is->timeout_ms = timeout_ms;
    is->owns = owns;
    is->opened = true;
    is->base.read = is_read;
    is->base.write = is_write;
    is->base.close = is_close_cb;
    is->base.user = is;
}

int iic_stream_open(iic_stream_t *is, const hal_i2c_config_t *cfg,
                    uint16_t addr, uint32_t timeout_ms)
{
    if (is == NULL || cfg == NULL) {
        return -1;
    }
    memset(is, 0, sizeof(*is));
    if (hal_i2c_init(&is->owned, cfg) != HAL_OK) {
        return -1;
    }
    is_bind(is, &is->owned, addr, timeout_ms, true);
    return 0;
}

int iic_stream_attach(iic_stream_t *is, hal_i2c_t *i2c, uint16_t addr,
                      uint32_t timeout_ms)
{
    if (is == NULL || i2c == NULL) {
        return -1;
    }
    memset(is, 0, sizeof(*is));
    is_bind(is, i2c, addr, timeout_ms, false);  /* 不接管所有权 */
    return 0;
}

void iic_stream_set_addr(iic_stream_t *is, uint16_t addr)
{
    if (is != NULL) {
        is->addr = addr;
    }
}

void iic_stream_set_timeout(iic_stream_t *is, uint32_t timeout_ms)
{
    if (is != NULL) {
        is->timeout_ms = timeout_ms;
    }
}

bool iic_stream_opened(const iic_stream_t *is)
{
    return (is != NULL) && is->opened;
}

void iic_stream_close(iic_stream_t *is)
{
    if (is == NULL || !is->opened) {
        return;
    }
    if (is->owns && is->i2c != NULL) {
        (void)hal_i2c_deinit(is->i2c);
    }
    is->i2c = NULL;
    is->opened = false;
    is->owns = false;
}

stream_t *iic_stream_io(iic_stream_t *is)
{
    return (is != NULL) ? &is->base : NULL;
}

hal_i2c_t *iic_stream_handle(iic_stream_t *is)
{
    return (is != NULL) ? is->i2c : NULL;
}

uint16_t iic_stream_addr(const iic_stream_t *is)
{
    return (is != NULL) ? is->addr : 0U;
}
