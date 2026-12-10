/*
 * banner.c - 启动 banner（ASCII 艺术字 "Robotos"）
 *
 * 只在开机时打印一次，不占用堆内存：字模为静态字符串常量。
 */

#include "banner.h"
#include "common.h"

#include "ros.h"

#include <stddef.h>
#include <stdint.h>

/* 字模：每行一条，NULL 结尾 */
static const char *const k_banner[] = {
    "",
    "   ____          _             _",
    "  |  _ \\   ___  | |__    ___  | |_   ___   ___",
    "  | |_) | / _ \\ |  _ \\  / _ \\ | __| / _ \\ / __|",
    "  |  _ < | (_) || |_) || (_) || |_ | (_) |\\__ \\",
    "  |_| \\_\\ \\___/ |_.__/  \\___/  \\__| \\___/ |___/",
    "",
    NULL
};

void banner_print(void)
{
    uint32_t i;

    for (i = 0U; k_banner[i] != NULL; i++) {
        printf("%s\n", k_banner[i]);
    }
}
