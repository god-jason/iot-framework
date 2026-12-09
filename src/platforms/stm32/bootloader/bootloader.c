/*
 * bootloader.c - STM32 串口升级 Bootloader 主流程（F1/F4 共用）
 *
 * 模块划分：
 *   boot_uart.c   UART1 收发 + SysTick 毫秒时基
 *   boot_ota.c    OTA 包头检测/应用 + 串口升级协议
 *   boot_meta.c   启动状态（tries/crash）KV 存储
 *   boot_config.h 编译期功能开关（BOOT_OTA_DEFLATE 等）
 *
 * 分区与升级参数见 src/platforms/stm32<family> 或 apps/<board> 中的 partition.h：
 *   - F103：单 App 槽，Boot 8K / KV 8K×2 / App 52K / 升级包 52K（无文本日志）；
 *   - F407：单 App 槽，Boot 16K / KV 16K×2 / 错误日志 16K /
 *            App 192K / 升级包 256K。
 *
 * 启动状态只保存 tries/crash（KV 区，src/storage/fkv）；OTA 信息不落盘：
 * OTA 区自带包头（src/storage/fota/fota.h），Bootloader 每次启动直接检测
 * 包头的魔术字/头 CRC/长度，有效则升级。升级成功后擦除 OTA 区；升级中断
 * （掉电/复位）时包头仍在，下次启动重新升级——不需要进度/续传。
 *
 * 串口 OTA 协议见 boot_ota.c；是否启用由 boot_config.h 的 BOOT_UART_UPDATE
 * 控制（默认关闭）。
 *
 * 不依赖 HAL / RTOS / libc，限制在 Flash 首个扇区。
 */

#include "boot_meta.h"
#include "boot_uart.h"
#include "boot_ota.h"

#include <stddef.h>

/* 芯片头：仅跳转 APP 前关闭 SysTick / 设置 VTOR 用 */
#if defined(STM32F10X_LD) || defined(STM32F10X_MD) || \
    defined(STM32F10X_HD) || defined(STM32F10X_CL) || defined(STM32F10X_XL)
#include "stm32f10x.h"
#elif defined(STM32F4xx) || defined(STM32F407xx)
#include "stm32f4xx.h"
#endif

#if BOOT_UART_UPDATE
#define UPDATE_HANDSHAKE_MS     500U
#endif

#if defined(FLASH_LOG_BASE) && (FLASH_LOG_SIZE > 0U)
#define BOOT_HAS_LOG    1
#endif

void SystemInit(void)
{
}

void SVC_Handler(void)
{
    for (;;) {
    }
}

void PendSV_Handler(void)
{
    for (;;) {
    }
}

/* 打印错误日志尾部（最多 2KB，避免大分区全文打印拖慢启动） */
#ifdef BOOT_HAS_LOG
static void print_error_log(void)
{
    const uint8_t *p = (const uint8_t *)(uintptr_t)FLASH_LOG_BASE;
    uint32_t end = 0U;
    uint32_t start;
    uint32_t i;

    while (end < FLASH_LOG_SIZE && p[end] != 0xFFU) {
        end++;
    }
    if (end == 0U) {
        return;
    }
    start = (end > 2048U) ? (end - 2048U) : 0U;
    while (start < end && p[start] != '\n') {
        start++;
    }
    if (start < end) {
        start++;
    }

    boot_uart_puts("\r\n[BOOT] error log (tail):\r\n");
    for (i = start; i < end; i++) {
        uint8_t c = p[i];

        if ((c >= 0x20U && c < 0x7FU) || c == '\r' || c == '\n') {
            boot_uart_putc(c);
        }
    }
    boot_uart_puts("\r\n");
}
#endif /* BOOT_HAS_LOG */

/* 向量表合法性：SP 在 SRAM 内、复位向量落在本槽范围内 */
static bool image_valid(uint32_t base)
{
    uint32_t sp = *(volatile uint32_t *)(uintptr_t)base;
    uint32_t pc = *(volatile uint32_t *)(uintptr_t)(base + 4U);

    if (sp < 0x20000000U || sp > FLASH_SRAM_END) {
        return false;
    }
    return (pc >= base) && (pc < (base + FLASH_APP_SIZE));
}

static void jump_to(uint32_t base)
{
    uint32_t sp = *(volatile uint32_t *)(uintptr_t)base;
    uint32_t pc = *(volatile uint32_t *)(uintptr_t)(base + 4U);

    SysTick->CTRL = 0U;
    SysTick->VAL = 0U;
    SCB->ICSR = (1UL << 25);

    SCB->VTOR = base;

    __asm volatile ("cpsid i" ::: "memory");
    __asm volatile ("msr msp, %0" :: "r" (sp));
    __asm volatile ("msr control, %0" :: "r" (0));
    __asm volatile ("isb");
    __asm volatile ("cpsie i" ::: "memory");
    ((void (*)(void))(uintptr_t)pc)();

    for (;;) {
    }
}

/*
 * 等待串口升级；未启用 BOOT_UART_UPDATE 时停在 Bootloader，
 * 只能通过预留的 OTA 区（若有）或重新烧写恢复。
 */
static void wait_ota_loop(void)
{
    for (;;) {
#if BOOT_UART_UPDATE
        if (boot_uart_wait_req(1000U)) {
            boot_ota_update();
        }
#endif
    }
}

int main(void)
{
    boot_state_t st;
    int rc;

    boot_uart_init();
    boot_state_load(&st);

    boot_uart_puts("\r\n[BOOT] " FLASH_BANNER "\r\n");
    boot_uart_puts("[BOOT] tries=");
    boot_uart_put_dec(st.tries);
    boot_uart_puts(" crash=");
    boot_uart_put_dec(st.crash);
    boot_uart_puts("\r\n");

#ifdef BOOT_HAS_LOG
    print_error_log();
#endif

#if BOOT_UART_UPDATE
    boot_uart_puts("[BOOT] wait 'R' 500ms\r\n");
    if (boot_uart_wait_req(UPDATE_HANDSHAKE_MS)) {
        boot_ota_update();              /* 成功后复位，失败则继续启动流程 */
    }
#else
    boot_uart_puts("[BOOT] uart update disabled\r\n");
#endif

    /*
     * 每次启动直接检测 OTA 区包头：有效则升级。
     * 升级中断（掉电/复位）时包头仍在，下次启动会重新升级。
     */
    rc = boot_ota_apply(&st);
    if (rc < 0) {
        boot_uart_puts("[BOOT] apply failed, wait OTA\r\n");
        wait_ota_loop();
    }

    /* 启动失败超过上限：停在 Bootloader 等待串口 OTA */
    if (st.tries > BOOT_MAX_TRIES) {
        boot_uart_puts("[BOOT] boot failures > ");
        boot_uart_put_dec(BOOT_MAX_TRIES);
        boot_uart_puts(", wait OTA\r\n");
        wait_ota_loop();
    }

    if (st.tries < 0xFFFFFFFFU) {
        st.tries++;
    }
    (void)boot_state_save(&st);

    if (!image_valid(FLASH_APP_BASE)) {
        boot_uart_puts("[BOOT] app invalid, wait OTA\r\n");
        wait_ota_loop();
    }

    boot_uart_puts("[BOOT] boot APP\r\n");
    boot_uart_flush();
    boot_delay_ms(10U);
    jump_to(FLASH_APP_BASE);
    return 0;
}
