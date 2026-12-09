/*
 * boot_ota.c - OTA 升级检测、应用与串口接收（F1/F4 共用）
 *
 * 启动时直接检测 OTA 区包头（src/storage/fota/fota.h）：有效则擦除 APP 区并写入
 * 镜像（压缩包流式解压，开关见 boot_config.h），成功后擦除 OTA 区；
 * 升级中断时包头仍在，下次启动重新升级，不需要进度/续传。
 *
 * 串口 OTA 协议（仅 BOOT_UART_UPDATE=1 时编译）：
 *   1. 上位机发送 'R'，随后发送 len(4B) + crc(4B)，len 为整包长度；
 *   2. Bootloader 先收 32B 包头并校验，再擦除 OTA 区，回 ACK；
 *   3. 上位机发送包头之后的负载，Bootloader 逐块写入 OTA 区；
 *   4. 校验整包 CRC 后复位，下次启动检测包头并升级。
 *
 * 不依赖 HAL / RTOS / libc。
 */

#include "boot_ota.h"
#include "boot_config.h"
#include "boot_uart.h"
#include "fota.h"

#include "board_flash.h"
#include "crc32.h"

#if BOOT_OTA_DEFLATE
#include "deflate.h"
#endif

#include <stddef.h>

#if BOOT_UART_UPDATE
#if defined(STM32F10X_MD)
#include "stm32f10x.h"
#elif defined(STM32F4xx) || defined(STM32F407xx)
#include "stm32f4xx.h"
#endif

#define UPDATE_BYTE_TIMEOUT_MS  3000U
#define BOOT_ACK_CHAR           0x06U
#define BOOT_NAK_CHAR           0x15U
#endif /* BOOT_UART_UPDATE */

#define COPY_CHUNK              1024U

static uint8_t s_copy_buf[COPY_CHUNK];

/* 读取 OTA 区包头并校验（结构 + 板级范围），无有效包头返回 false */
static bool ota_hdr_read(fota_hdr_t *h)
{
    const volatile uint8_t *p = (const volatile uint8_t *)(uintptr_t)FLASH_OTA_BASE;
    uint8_t *d = (uint8_t *)h;
    uint32_t i;

    for (i = 0U; i < FOTA_HDR_SIZE; i++) {
        d[i] = p[i];
    }
    if (!fota_hdr_valid(h)) {
        return false;
    }
    return h->image_len <= FLASH_APP_SIZE &&
           h->data_len <= (FLASH_OTA_SIZE - FOTA_HDR_SIZE);
}

/* 校验 OTA 区负载完整（擦除 APP 之前先确认数据源可用） */
static bool ota_data_ok(const fota_hdr_t *h)
{
    return crc32((const void *)(uintptr_t)(FLASH_OTA_BASE + FOTA_HDR_SIZE),
                 h->data_len) == h->data_crc;
}

/* 升级成功：擦除 OTA 区，去掉包头魔术字 */
static void ota_clear(void)
{
#ifdef FLASH_OTA_ERASE_FULL
    (void)board_flash_erase(FLASH_OTA_BASE, FLASH_OTA_SIZE);
#else
    (void)board_flash_erase(FLASH_OTA_BASE, FLASH_OTA_HDR_ERASE);
#endif
}

/* 原始镜像：从包头之后整段拷入 APP 区 */
static bool app_copy_raw(const fota_hdr_t *h)
{
    uint32_t off = 0U;
    uint32_t n;
    uint32_t i;

    boot_uart_puts("[BOOT] writing app");
    while (off < h->data_len) {
        n = h->data_len - off;
        if (n > COPY_CHUNK) {
            n = COPY_CHUNK;
        }
        for (i = 0U; i < n; i++) {
            s_copy_buf[i] = *(const volatile uint8_t *)(uintptr_t)
                            (FLASH_OTA_BASE + FOTA_HDR_SIZE + off + i);
        }
        if (board_flash_write(FLASH_APP_BASE + off, s_copy_buf, n) != 0) {
            boot_uart_puts("\r\n[BOOT] copy failed\r\n");
            return false;
        }
        off += n;
        if ((off % FLASH_PROGRESS_STEP) == 0U) {
            boot_uart_putc('.');
        }
    }
    boot_uart_puts("\r\n");
    return true;
}

#if BOOT_OTA_DEFLATE
/* 压缩镜像：流式解压（1KB 一批）边解压边写 APP 区 */
static bool app_inflate(const fota_hdr_t *h)
{
    static deflate_inflate_t s_inflate;
    uint32_t off = 0U;
    int done = 0;

    if (deflate_inflate_begin(&s_inflate,
            (const void *)(uintptr_t)(FLASH_OTA_BASE + FOTA_HDR_SIZE),
            h->data_len) != DEFLATE_OK) {
        boot_uart_puts("[BOOT] inflate init failed\r\n");
        return false;
    }

    boot_uart_puts("[BOOT] inflate app");
    while (done == 0) {
        uint32_t produced = 0U;

        if (deflate_inflate_run(&s_inflate, s_copy_buf, sizeof(s_copy_buf),
                                &produced, &done) != DEFLATE_OK) {
            boot_uart_puts("\r\n[BOOT] inflate failed\r\n");
            return false;
        }
        if (produced != 0U) {
            if ((off + produced) > h->image_len) {
                boot_uart_puts("\r\n[BOOT] inflate overflow\r\n");
                return false;
            }
            if (board_flash_write(FLASH_APP_BASE + off, s_copy_buf,
                                  produced) != 0) {
                boot_uart_puts("\r\n[BOOT] copy failed\r\n");
                return false;
            }
            off += produced;
            if ((off % FLASH_PROGRESS_STEP) < produced) {
                boot_uart_putc('.');
            }
        }
    }
    boot_uart_puts("\r\n");

    if (off != h->image_len) {
        boot_uart_puts("[BOOT] inflate length mismatch\r\n");
        return false;
    }
    return true;
}
#endif /* BOOT_OTA_DEFLATE */

int boot_ota_apply(boot_state_t *s)
{
    fota_hdr_t h;

    if (!ota_hdr_read(&h)) {
        return 0;
    }

    boot_uart_puts("[BOOT] OTA found: image=");
    boot_uart_put_dec(h.image_len);
    boot_uart_puts(" data=");
    boot_uart_put_dec(h.data_len);
    boot_uart_puts(" flags=");
    boot_uart_put_dec(h.flags);
    boot_uart_puts("\r\n");

    if (!ota_data_ok(&h)) {
        boot_uart_puts("[BOOT] OTA data crc mismatch, ignore\r\n");
        ota_clear();
        return 0;
    }

#if !BOOT_OTA_DEFLATE
    if ((h.flags & FOTA_FLAG_DEFLATE) != 0U) {
        boot_uart_puts("[BOOT] compressed OTA not supported\r\n");
        return -1;
    }
#endif

    boot_uart_puts("[BOOT] erase app area\r\n");
    if (board_flash_erase(FLASH_APP_BASE, h.image_len) != 0) {
        boot_uart_puts("[BOOT] erase app failed\r\n");
        return -1;
    }

#if BOOT_OTA_DEFLATE
    if ((h.flags & FOTA_FLAG_DEFLATE) != 0U) {
        if (!app_inflate(&h)) {
            return -1;
        }
    } else
#endif
    {
        if (!app_copy_raw(&h)) {
            return -1;
        }
    }

    if (crc32((const void *)(uintptr_t)FLASH_APP_BASE, h.image_len)
        != h.image_crc) {
        boot_uart_puts("[BOOT] verify failed, wait OTA\r\n");
        return -1;
    }

    ota_clear();
    s->tries = 0U;
    s->crash = 0U;
    (void)boot_state_save(s);
    boot_uart_puts("[BOOT] upgrade complete\r\n");
    return 1;
}

#if BOOT_UART_UPDATE
void boot_ota_update(void)
{
    uint32_t len = 0U;
    uint32_t crc = 0U;
    uint32_t got = 0U;
    uint32_t calc = 0xFFFFFFFFU;
    uint8_t buf[64];
    fota_hdr_t hdr;
    uint8_t *hp = (uint8_t *)&hdr;
    uint32_t n = 0U;
    uint32_t i;
    uint32_t next_dot = 4096U;

    boot_uart_puts("[BOOT] OTA request, target area OTA\r\n");
    boot_uart_putc(BOOT_ACK_CHAR);

    if (boot_uart_read_u32(UPDATE_BYTE_TIMEOUT_MS, &len) != 0 ||
        boot_uart_read_u32(UPDATE_BYTE_TIMEOUT_MS, &crc) != 0 ||
        len <= FOTA_HDR_SIZE || len > FLASH_OTA_SIZE) {
        boot_uart_puts("[BOOT] OTA error: bad header\r\n");
        boot_uart_putc(BOOT_NAK_CHAR);
        return;
    }
    boot_uart_puts("[BOOT] OTA len=");
    boot_uart_put_hex32(len);
    boot_uart_puts(" crc=");
    boot_uart_put_hex32(crc);
    boot_uart_puts("\r\n");

    /* 先收包头并校验，再擦除，避免破坏 OTA 区中已有的升级包 */
    for (i = 0U; i < FOTA_HDR_SIZE; i++) {
        int c = boot_uart_getc(UPDATE_BYTE_TIMEOUT_MS);

        if (c < 0) {
            boot_uart_puts("[BOOT] OTA error: rx timeout\r\n");
            boot_uart_putc(BOOT_NAK_CHAR);
            return;
        }
        hp[i] = (uint8_t)c;
    }
    if (!fota_hdr_valid(&hdr) || hdr.data_len != (len - FOTA_HDR_SIZE) ||
        hdr.image_len > FLASH_APP_SIZE) {
        boot_uart_puts("[BOOT] OTA error: bad package header\r\n");
        boot_uart_putc(BOOT_NAK_CHAR);
        return;
    }

#ifdef FLASH_OTA_ERASE_FULL
    /* 扇区擦除：整块 OTA 区一起擦 */
    if (board_flash_erase(FLASH_OTA_BASE, FLASH_OTA_SIZE) != 0) {
#else
    /* 页擦除：只擦本次升级包覆盖的页 */
    if (board_flash_erase(FLASH_OTA_BASE, len) != 0) {
#endif
        boot_uart_puts("[BOOT] OTA error: erase failed\r\n");
        boot_uart_putc(BOOT_NAK_CHAR);
        return;
    }
    if (board_flash_write(FLASH_OTA_BASE, &hdr, FOTA_HDR_SIZE) != 0) {
        boot_uart_puts("[BOOT] OTA error: flash write\r\n");
        boot_uart_putc(BOOT_NAK_CHAR);
        return;
    }
    calc = crc32_update(calc, &hdr, FOTA_HDR_SIZE);
    got = FOTA_HDR_SIZE;

    boot_uart_puts("[BOOT] OTA erase done, receiving");
    boot_uart_putc(BOOT_ACK_CHAR);

    while (got < len) {
        int c = boot_uart_getc(UPDATE_BYTE_TIMEOUT_MS);

        if (c < 0) {
            boot_uart_puts("\r\n[BOOT] OTA error: rx timeout\r\n");
            boot_uart_putc(BOOT_NAK_CHAR);
            return;
        }
        buf[n++] = (uint8_t)c;
        got++;
        if (n == sizeof(buf) || got == len) {
            calc = crc32_update(calc, buf, n);
            if (board_flash_write(FLASH_OTA_BASE + got - n, buf, n) != 0) {
                boot_uart_puts("\r\n[BOOT] OTA error: flash write\r\n");
                boot_uart_putc(BOOT_NAK_CHAR);
                return;
            }
            n = 0U;
        }
        if (got >= next_dot) {
            boot_uart_putc('.');
            next_dot += 4096U;
        }
    }
    boot_uart_puts("\r\n");

    if ((calc ^ 0xFFFFFFFFU) != crc) {
        boot_uart_puts("[BOOT] OTA error: crc mismatch\r\n");
        boot_uart_putc(BOOT_NAK_CHAR);
        return;
    }

    /* 升级包已写入 OTA 区：复位后由开机检测包头并升级 */
    boot_uart_puts("[BOOT] OTA ok, rebooting\r\n");
    boot_uart_putc(BOOT_ACK_CHAR);
    boot_uart_flush();
    boot_delay_ms(20U);
    NVIC_SystemReset();
}
#endif /* BOOT_UART_UPDATE */
