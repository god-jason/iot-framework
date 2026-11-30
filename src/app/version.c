/*
 * version.c - 版本 / 构建信息注册表
 *
 * 内置项在首次使用（注册 / 查询 / 打印）时自动登记，业务代码可用
 * version_register() 追加自己的信息。条目保存在 vec_t 中；name/value
 * 只保存指针，必须是静态生命周期字符串。
 */

#include "version.h"
#include "ros.h"
#include "roshell_config.h"
#include "strings.h"
#include "vec.h"

#include <stddef.h>
#include <string.h>

/* ------------------------------ 固定信息 ------------------------------ */

#define VERSION_PROJECT     "robotos"
#define VERSION_LICENSE     "MIT"
#define VERSION_COPYRIGHT   "Copyright (c) 2026 zgwit Ltd"

#if defined(ROS_PLATFORM_STM32)
#  if defined(ROS_STM32_F1)
#    define VERSION_PLATFORM "STM32F1"
#  elif defined(ROS_STM32_F4)
#    define VERSION_PLATFORM "STM32F4"
#  elif defined(ROS_STM32_H7)
#    define VERSION_PLATFORM "STM32H7"
#  else
#    define VERSION_PLATFORM "STM32"
#  endif
#elif defined(ROS_PLATFORM_PC)
#  if defined(_WIN32)
#    define VERSION_PLATFORM "Windows"
#  elif defined(__linux__)
#    define VERSION_PLATFORM "Linux"
#  elif defined(__APPLE__)
#    define VERSION_PLATFORM "macOS"
#  else
#    define VERSION_PLATFORM "PC"
#  endif
#elif defined(ROS_PLATFORM_AVR)
#  define VERSION_PLATFORM "AVR"
#else
#  define VERSION_PLATFORM "unknown"
#endif

#if defined(__clang__)
#  define VERSION_COMPILER "Clang " __clang_version__
#elif defined(__GNUC__)
#  define VERSION_COMPILER "GCC " __VERSION__
#elif defined(_MSC_VER)
#  define VERSION_COMPILER "MSVC"
#else
#  define VERSION_COMPILER "unknown"
#endif

/* ------------------------------ 注册表 ------------------------------ */

static vec_t s_items;
static bool  s_ready;

/* 追加条目（不触发初始化，供 version_init 内部使用） */
static int version_add(const char *name, const char *value)
{
    version_item_t item;

    if (name == NULL || value == NULL) {
        return -1;
    }
    item.name = name;
    item.value = value;
    return vec_push(&s_items, &item);
}

void version_init(void)
{
    if (s_ready) {
        return;
    }
    s_ready = true;                 /* 先置位，避免 version_add 递归初始化 */
    if (vec_init(&s_items, sizeof(version_item_t), 8U) != 0) {
        return;
    }

    (void)version_add("project", VERSION_PROJECT);
    (void)version_add("kernel", ROS_VERSION);
    (void)version_add("roshell", ROSHELL_VERSION);
    (void)version_add("build", __DATE__ " " __TIME__);
    (void)version_add("compiler", VERSION_COMPILER);
    (void)version_add("platform", VERSION_PLATFORM);
    (void)version_add("license", VERSION_LICENSE);
    (void)version_add("copyright", VERSION_COPYRIGHT);
}

int version_register(const char *name, const char *value)
{
    version_init();
    return version_add(name, value);
}

const char *version_get(const char *name)
{
    uint32_t i;
    uint32_t n;

    if (name == NULL) {
        return NULL;
    }
    version_init();
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const version_item_t *it = (const version_item_t *)vec_at(&s_items, i);

        if (it != NULL && strcmp(it->name, name) == 0) {
            return it->value;
        }
    }
    return NULL;
}

uint32_t version_count(void)
{
    version_init();
    return vec_size(&s_items);
}

const version_item_t *version_item(uint32_t index)
{
    version_init();
    return (const version_item_t *)vec_at(&s_items, index);
}

void version_print(void)
{
    uint32_t i;
    uint32_t n;

    version_init();
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const version_item_t *it = (const version_item_t *)vec_at(&s_items, i);

        if (it != NULL) {
            ros_printf("%s: %s\n", it->name, it->value);
        }
    }
}

int version_format(char *buf, size_t cap)
{
    uint32_t i;
    uint32_t n;
    uint32_t pos = 0U;

    if (buf == NULL || cap == 0U) {
        return -1;
    }
    buf[0] = '\0';

    version_init();
    n = vec_size(&s_items);
    for (i = 0U; i < n; i++) {
        const version_item_t *it = (const version_item_t *)vec_at(&s_items, i);
        int w;

        if (it == NULL || pos >= (uint32_t)cap - 1U) {
            continue;
        }
        w = str_printf(&buf[pos], (uint32_t)(cap - pos), "%s: %s\n",
                       it->name, it->value);
        if (w < 0) {
            break;
        }
        if ((size_t)w >= cap - pos) {
            pos = (uint32_t)cap - 1U;       /* 已截断 */
            break;
        }
        pos += (uint32_t)w;
    }
    return (int)pos;
}
