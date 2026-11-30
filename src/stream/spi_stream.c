/*
 * spi_stream.c - SPI 字节流（hal_spi 适配）
 *
 * 每次 stream_read/stream_write 视为一次独立事务：
 *   拉低片选 → 收发 → 拉高片选。
 */

#include "spi_stream.h"

#include "hal_def.h"
#include "ros.h"

#include <string.h>

/* ============================== 回调 ============================== */

static int sp_read(stream_t *s, void *buf, uint32_t len)
{
    spi_stream_t *ss = (spi_stream_t *)s;
    int rc;

    if (ss == NULL || !ss->opened || ss->dev.handle == NULL || buf == NULL ||
        len == 0U) {
        return -1;
    }
    hal_spi_dev_select(&ss->dev);
    rc = hal_spi_receive(ss->dev.handle, buf, (size_t)len, ss->dev.timeout_ms);
    hal_spi_dev_deselect(&ss->dev);

    if (rc == HAL_OK) {
        return (int)len;
    }
    return (rc == HAL_TIMEOUT) ? 0 : -1;    /* 超时：本轮无数据 */
}

static int sp_write(stream_t *s, const void *buf, uint32_t len)
{
    spi_stream_t *ss = (spi_stream_t *)s;
    int rc;

    if (ss == NULL || !ss->opened || ss->dev.handle == NULL || buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    hal_spi_dev_select(&ss->dev);
    rc = hal_spi_transmit(ss->dev.handle, buf, (size_t)len,
                          ss->dev.timeout_ms);
    hal_spi_dev_deselect(&ss->dev);

    return (rc == HAL_OK) ? (int)len : -1;
}

static int sp_close_cb(stream_t *s)
{
    spi_stream_close((spi_stream_t *)s);
    return 0;
}

/* ============================== 绑定 ============================== */

static void sp_bind(spi_stream_t *ss, hal_spi_t *spi, uint16_t cs,
                    uint32_t timeout_ms, bool owns)
{
    ss->dev.handle = spi;
    ss->dev.cs = cs;
    ss->dev.timeout_ms = timeout_ms;
    ss->owns = owns;
    ss->opened = true;
    ss->base.read = sp_read;
    ss->base.write = sp_write;
    ss->base.close = sp_close_cb;
    ss->base.user = ss;
}

int spi_stream_open(spi_stream_t *ss, const hal_spi_config_t *cfg, uint16_t cs,
                    uint32_t timeout_ms)
{
    if (ss == NULL || cfg == NULL) {
        return -1;
    }
    memset(ss, 0, sizeof(*ss));
    if (hal_spi_init(&ss->owned, cfg) != HAL_OK) {
        return -1;
    }
    sp_bind(ss, &ss->owned, cs, timeout_ms, true);
    return 0;
}

int spi_stream_attach(spi_stream_t *ss, hal_spi_t *spi, uint16_t cs,
                      uint32_t timeout_ms)
{
    if (ss == NULL || spi == NULL) {
        return -1;
    }
    memset(ss, 0, sizeof(*ss));
    sp_bind(ss, spi, cs, timeout_ms, false);    /* 不接管所有权 */
    return 0;
}

void spi_stream_set_timeout(spi_stream_t *ss, uint32_t timeout_ms)
{
    if (ss != NULL) {
        ss->dev.timeout_ms = timeout_ms;
    }
}

bool spi_stream_opened(const spi_stream_t *ss)
{
    return (ss != NULL) && ss->opened;
}

void spi_stream_close(spi_stream_t *ss)
{
    if (ss == NULL || !ss->opened) {
        return;
    }
    if (ss->owns && ss->dev.handle != NULL) {
        (void)hal_spi_deinit(ss->dev.handle);
    }
    ss->dev.handle = NULL;
    ss->opened = false;
    ss->owns = false;
}

stream_t *spi_stream_io(spi_stream_t *ss)
{
    return (ss != NULL) ? &ss->base : NULL;
}

hal_spi_dev_t *spi_stream_dev(spi_stream_t *ss)
{
    return (ss != NULL) ? &ss->dev : NULL;
}
