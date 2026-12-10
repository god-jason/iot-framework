/*
 * protocol.c - 协议注册表实现
 *
 * 注册表：map_t s_protocols（name -> const protocol_t*）。
 * 只保存调用方给的指针，不复制协议描述；注册发生在启动阶段（单线程），
 * 运行期只读查找，因此不加锁。
 */

#include "protocol.h"

#include "libc/mem.h"

#include <string.h>

/* 注册表（单例） */
static map_t s_protocols;
static bool  s_ready;

/* 首次访问时初始化注册表 */
static void protocols_ensure(void)
{
    if (!s_ready) {
        (void)map_init(&s_protocols);
        s_ready = true;
    }
}

/* ============================== 注册表 ============================== */

int protocol_register(const protocol_t *proto)
{
    if (proto == NULL || proto->name == NULL || proto->name[0] == '\0' ||
        proto->create == NULL) {
        return PROTOCOL_ERR_PARAM;
    }
    protocols_ensure();

    /* 直接存指针：同名时 map_put 只更新值 */
    if (!map_put(&s_protocols, proto->name, (void *)proto)) {
        return PROTOCOL_ERR_NOMEM;
    }
    return PROTOCOL_OK;
}

int protocol_unregister(const char *name)
{
    if (name == NULL) {
        return PROTOCOL_ERR_PARAM;
    }
    if (!s_ready || !map_contains(&s_protocols, name)) {
        return PROTOCOL_ERR_NOENT;
    }
    (void)map_remove(&s_protocols, name);
    return PROTOCOL_OK;
}

const protocol_t *protocol_find(const char *name)
{
    if (name == NULL || !s_ready) {
        return NULL;
    }
    return (const protocol_t *)map_get_ptr(&s_protocols, name);
}

uint32_t protocol_count(void)
{
    return s_ready ? map_size(&s_protocols) : 0U;
}



void protocol_reset(void)
{
    if (s_ready) {
        map_clear(&s_protocols);
    }
}

/* ============================== 实例 ============================== */

void *protocol_create(const char *name, stream_t *io, var_t *config)
{
    const protocol_t *proto = protocol_find(name);

    if (proto == NULL) {
        return NULL;
    }
    return proto->create(io, config);
}
