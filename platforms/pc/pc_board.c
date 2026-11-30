/*
 * pc_board.c - PC 平台的板级钩子
 *
 * PC 没有真实的板级串口/RS485 设备，这里提供"空实现"：
 *   - board_shell_uart()：控制台串口（PC 上不存在）；
 *   - board_uart_by_name()：按名字取串口（PC 上不存在）。
 *
 * 之所以要在 PC 上显式定义：Windows/PE 目标下未定义的 weak 符号地址并非 0
 * （是弱占位 thunk），调用方判断 "符号 != NULL" 会误判为可用，直接调用会
 * 触发访问违例。给出真实的空实现后，弱引用能正确绑定到这里。
 * MCU 平台（STM32 等）由板级文件提供同名强符号，覆盖这里的定义。
 */

#include "hal_uart.h"

/* PC 无板级控制台串口 */
hal_uart_t *board_shell_uart(void)
{
    return NULL;
}

/* PC 无任何板级串口设备 */
hal_uart_t *board_uart_by_name(const char *name)
{
    (void)name;
    return NULL;
}
