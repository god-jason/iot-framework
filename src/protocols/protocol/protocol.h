/*
 * protocol.h - 协议注册表（插件式协议工厂）
 *
 * 用法：
 *   1) 各协议实现一份 protocol_t（工厂 + 操作表），启动时注册：
 *          protocol_register(&modbus_protocol);
 *      注册表只保存指针，因此协议描述必须是静态常量（生命周期与程序一致）。
 *   2) 上层按名字创建实例（返回协议私有 ctx）：
 *          const protocol_t *p = protocol_find("modbus");
 *          void *ctx = protocol_create("modbus", io, cfg);
 *   3) 之后用内联转发接口操作实例，用完销毁：
 *          protocol_read(p, ctx, ...);
 *          protocol_destroy(p, ctx);
 */

#ifndef PROTOCOL_H
#define PROTOCOL_H

#include <stdbool.h>
#include <stdint.h>

#include "stream.h"
#include "thing.h"
#include "var.h"
#include "vec.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 返回码 */
#define PROTOCOL_OK             0
#define PROTOCOL_ERR_PARAM    (-1)     /* 参数非法 */
#define PROTOCOL_ERR_NOMEM    (-2)     /* 内存不足 */
#define PROTOCOL_ERR_NOTSUP   (-3)     /* 协议未实现该操作 */
#define PROTOCOL_ERR_NOENT    (-4)     /* 协议未注册 */
#define PROTOCOL_ERR_IO       (-5)     /* 收发失败 */

/*
 * 协议描述：工厂 + 操作表。
 * name / version 指向字符串常量；注册时只保存结构体指针，不复制内容，
 * 因此协议实现应以静态常量形式提供，且 name 唯一。
 */
typedef struct protocol {
    const char *name;                      /* 协议名（注册表键） */
    const char *version;                   /* 版本号，可为 NULL */

    /* 创建实例上下文（io 为字节流，config 为协议私有配置，均可为 NULL） */
    void *(*create)(stream_t *io, var_t *config);

    /* 读寄存器：reg 为寄存器区类型（THING_REG_*），out_len 返回字节数 */
    int (*read)(void *ctx, uint16_t address, uint16_t reg, uint16_t len,
                void *out, uint16_t *out_len);

    /* 写寄存器：len 入参为数据字节数，返回时更新为实际写入字节数 */
    int (*write)(void *ctx, uint16_t address, uint16_t reg, void *data,
                 uint16_t *len);

    /* 解码：把原始数据按物模型解码成 var 对象 */
    int (*decode)(void *ctx, thing_model_t *model, void *data, uint16_t len,
                  var_t *obj);

    /* 编码：把 var 对象按物模型编码成原始数据 */
    int (*encode)(void *ctx, thing_model_t *model, var_t *obj, void *data,
                  uint16_t *len);

    /* 销毁实例上下文 */
    int (*destroy)(void *ctx);

    /*
     * 规整物模型：按协议规则计算运行期信息（如读取块写入
     * model->pollers）。可为 NULL，表示协议不需要规整。
     */
    int (*normalize)(thing_model_t *model);
} protocol_t;

/* ============================== 注册表 ============================== */

/*
 * 注册协议：直接保存指针（不复制内容），同名覆盖。
 * 要求 proto->name 非空、proto->create 非空。
 * 返回 PROTOCOL_OK / PROTOCOL_ERR_PARAM / PROTOCOL_ERR_NOMEM。
 */
int protocol_register(const protocol_t *proto);

/* 注销协议：只从表中移除，不释放协议描述 */
int protocol_unregister(const char *name);

/* 查找协议：未注册返回 NULL */
const protocol_t *protocol_find(const char *name);

/* 已注册协议数量 */
uint32_t protocol_count(void);

/* 清空注册表（只清条目，不释放协议描述） */
void protocol_reset(void);

/* ============================== 实例 ============================== */

/*
 * 按协议名创建实例：查表后调用协议的 create，返回协议私有 ctx。
 * 协议未注册或 create 返回 NULL 时返回 NULL。
 */
void *protocol_create(const char *name, stream_t *io, var_t *config);

/* ============================== 内联转发 ============================== */
/*
 * 直接转发到协议操作表，不做 NULL 判断：
 * 调用方用 protocol_find() 拿到的协议指针保证非空且操作已实现。
 */

static inline int protocol_read(const protocol_t *p, void *ctx,
                                uint16_t address, uint16_t reg, uint16_t len,
                                void *out, uint16_t *out_len)
{
    return p->read(ctx, address, reg, len, out, out_len);
}

static inline int protocol_write(const protocol_t *p, void *ctx,
                                 uint16_t address, uint16_t reg, void *data,
                                 uint16_t *len)
{
    return p->write(ctx, address, reg, data, len);
}

static inline int protocol_decode(const protocol_t *p, void *ctx,
                                  thing_model_t *model, void *data, uint16_t len,
                                  var_t *obj)
{
    return p->decode(ctx, model, data, len, obj);
}

static inline int protocol_encode(const protocol_t *p, void *ctx,
                                  thing_model_t *model, var_t *obj, void *data,
                                  uint16_t *len)
{
    return p->encode(ctx, model, obj, data, len);
}

static inline int protocol_destroy(const protocol_t *p, void *ctx)
{
    return p->destroy(ctx);
}

static inline int protocol_normalize(const protocol_t *p, thing_model_t *model)
{
    if (p == NULL || p->normalize == NULL || model == NULL) {
        return PROTOCOL_ERR_NOTSUP;
    }
    return p->normalize(model);
}

#ifdef __cplusplus
}
#endif

#endif /* PROTOCOL_H */
