/*
 * app_crcbench.c - CRC32 性能对比命令（crcbench）
 *
 * 用 DWT 周期计数器测量同一块 4KB 数据在三种实现下的耗时：
 *   1. soft  ：逐字节逐位的原始算法（固件当前默认软件实现）
 *   2. table ：256 项查表（经典空间换时间）
 *   3. hw    ：STM32F4 CRC 外设，经 hal_crc 抽象调用
 *
 * 输出总周期数、每字节周期数与等效吞吐（按 168MHz 折算），并以软件实现
 * 为基准给出加速比。命令只做测量，不修改系统状态。
 */

#include "app_crcbench.h"

#include "ros.h"
#include "roshell_cmd.h"
#include "hal.h"
#include "stm32_cube.h"     /* DWT/CoreDebug；需在 hal.h 之后包含 */

#define BENCH_LEN       4096U
#define BENCH_PASSES    32U
#define BENCH_SYSCLK_HZ 168000000UL

#define CRC32_POLY      0x04C11DB7U
#define CRC32_INIT      0xFFFFFFFFU

static uint8_t s_buf[BENCH_LEN];
static uint32_t s_table[256];

typedef uint32_t (*bench_fn_t)(const uint8_t *data, uint32_t len);

static uint32_t bench_soft(const uint8_t *data, uint32_t len)
{
    uint32_t crc = CRC32_INIT;
    uint32_t i;
    uint8_t bit;

    for (i = 0U; i < len; i++) {
        crc ^= (uint32_t)data[i];
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ CRC32_INIT;
}

static void bench_table_build(void)
{
    uint32_t i;
    uint32_t bit;
    uint32_t crc;

    for (i = 0U; i < 256U; i++) {
        crc = i;
        for (bit = 0U; bit < 8U; bit++) {
            if ((crc & 1U) != 0U) {
                crc = (crc >> 1) ^ 0xEDB88320U;
            } else {
                crc >>= 1;
            }
        }
        s_table[i] = crc;
    }
}

static uint32_t bench_table(const uint8_t *data, uint32_t len)
{
    uint32_t crc = CRC32_INIT;
    uint32_t i;

    for (i = 0U; i < len; i++) {
        crc = (crc >> 8) ^ s_table[(crc ^ (uint32_t)data[i]) & 0xFFU];
    }
    return crc ^ CRC32_INIT;
}

static uint32_t bench_hw(const uint8_t *data, uint32_t len)
{
    static const hal_crc_config_t cfg = {
        HAL_CRC_WIDTH_32,
        CRC32_POLY,
        CRC32_INIT,
        true,
        true,
        CRC32_INIT
    };
    hal_crc_t handle = {0};
    uint32_t out = 0U;

    (void)hal_crc_init(&handle, &cfg);
    (void)hal_crc_reset(&handle);
    (void)hal_crc_calculate(&handle, data, len, &out);
    (void)hal_crc_deinit(&handle);
    return out;
}

static void bench_dwt_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
}

/* 返回总周期数；每次迭代扰动一个字节，避免编译器把不变量移出循环 */
static uint32_t bench_run(bench_fn_t fn, uint32_t len, uint32_t passes, uint32_t *mix)
{
    uint32_t start;
    uint32_t i;
    uint32_t acc = 0U;

    start = DWT->CYCCNT;
    for (i = 0U; i < passes; i++) {
        s_buf[(i * 37U) & (len - 1U)] ^= (uint8_t)(i + 1U);
        acc ^= fn(s_buf, len);
    }
    *mix = acc;
    return DWT->CYCCNT - start;
}

static void bench_report(const char *name, uint32_t cycles,
                         uint32_t bytes, uint32_t base_cycles)
{
    uint32_t cyc_b_x10 = (cycles * 10U) / bytes;
    uint32_t mbps_x10 = (uint32_t)(((uint64_t)bytes * 10ULL * BENCH_SYSCLK_HZ) / cycles / 1000000ULL);
    uint32_t speed_x10 = (base_cycles * 10U) / cycles;

    ros_printf("  %-5s: %8lu cyc  %3lu.%lu cyc/B  %3lu.%lu MB/s  x%lu.%lu\r\n",
               name, (unsigned long)cycles,
               (unsigned long)(cyc_b_x10 / 10U), (unsigned long)(cyc_b_x10 % 10U),
               (unsigned long)(mbps_x10 / 10U), (unsigned long)(mbps_x10 % 10U),
               (unsigned long)(speed_x10 / 10U), (unsigned long)(speed_x10 % 10U));
}

static int crcbench_cmd(roshell_t *rs, int argc, char **argv,
                        const rs_args_parsed_t *parsed, void *user)
{
    uint32_t bytes = BENCH_LEN * BENCH_PASSES;
    uint32_t soft_cycles;
    uint32_t table_cycles;
    uint32_t hw_cycles;
    uint32_t mix;
    uint32_t crc_soft;
    uint32_t crc_table;
    uint32_t crc_hw;
    uint32_t i;

    (void)rs;
    (void)argc;
    (void)argv;
    (void)parsed;
    (void)user;

    /* 固定伪随机数据，便于复现 */
    for (i = 0U; i < BENCH_LEN; i++) {
        s_buf[i] = (uint8_t)(i * 37U + 11U);
    }
    bench_table_build();
    bench_dwt_init();

    /* 先校验三种实现结果一致 */
    crc_soft = bench_soft(s_buf, BENCH_LEN);
    crc_table = bench_table(s_buf, BENCH_LEN);
    crc_hw = bench_hw(s_buf, BENCH_LEN);

    ros_printf("\r\n[crcbench] len=%lu passes=%lu bytes=%lu\r\n",
               (unsigned long)BENCH_LEN, (unsigned long)BENCH_PASSES,
               (unsigned long)bytes);
    if ((crc_soft == crc_table) && (crc_soft == crc_hw)) {
        ros_printf("  result check: OK (0x%08lX)\r\n", (unsigned long)crc_soft);
    } else {
        ros_printf("  result check: FAIL soft=0x%08lX table=0x%08lX hw=0x%08lX\r\n",
                   (unsigned long)crc_soft, (unsigned long)crc_table,
                   (unsigned long)crc_hw);
    }

    soft_cycles = bench_run(bench_soft, BENCH_LEN, BENCH_PASSES, &mix);
    table_cycles = bench_run(bench_table, BENCH_LEN, BENCH_PASSES, &mix);
    hw_cycles = bench_run(bench_hw, BENCH_LEN, BENCH_PASSES, &mix);
    (void)mix;

    bench_report("soft", soft_cycles, bytes, soft_cycles);
    bench_report("table", table_cycles, bytes, soft_cycles);
    bench_report("hw", hw_cycles, bytes, soft_cycles);
    return 0;
}

static const rs_cmd_t s_crcbench_cmd = {
    .name = "crcbench",
    .desc = "CRC32 纯软件/查表/硬件性能对比",
    .usage = "crcbench",
    .args = NULL,
    .arg_count = 0,
    .on_start = crcbench_cmd,
};

int app_crcbench_register(void)
{
    return rs_cmd_register(&s_crcbench_cmd);
}
