#ifndef CONFIG_H
#define CONFIG_H

/*
 * config.h - 基于 fkv 的配置存储（单例）
 * ============================================================================
 *
 * 进程内只保留一份配置存储上下文：config_init() 只绑定 fkv 实例，
 * 读写均需显式传入 KV 键（config_*）。
 *
 * 直接调用 src/fkv 的接口：
 *   - save   = fkv_put（追加记录，Header/Payload 回读校验后最后写 Commit）
 *   - load   = fkv_get（取该键最新值）
 *   - delete = fkv_del（追加墓碑记录，旧数据由压缩回收）
 *
 * 双区滚动、CRC32、掉电恢复与压缩全部由 fkv 负责；本层只做参数检查与
 * 错误码归一化，不直接访问 Flash，也不依赖具体芯片的地址与擦写原语。
 *
 * 用法：
 *   config_init(boot_kv(), 1U, sizeof(my_cfg));
 *   config_load(KEY, &my_cfg, sizeof(my_cfg));
 *   config_save(KEY, &my_cfg, sizeof(my_cfg));
 */

#include "fkv.h"
#include "struct.h"

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 返回码（NONE 表示尚无配置记录） */
#define CONFIG_OK           0
#define CONFIG_NONE         1
#define CONFIG_ERR_PARAM    (-1)
#define CONFIG_ERR_IO       (-2)
#define CONFIG_ERR_SIZE     (-3)

/*
 * 绑定 fkv 实例。
 * version / max_size 记录在上下文中，供后续扩展使用。
 * 返回 CONFIG_OK 或 CONFIG_ERR_PARAM（参数非法）。
 */
int config_init(fkv_t *kv, uint16_t version, uint32_t max_size);

/* 检查指定键的配置是否存在：CONFIG_OK / CONFIG_NONE / 错误码 */
int config_check(const char *key);

/* ============================ 配置类型注册 ============================ */

/*
 * 一个已注册的配置类型：
 *   id               KV 字符串键，记录以该键存放在 config_init 绑定的 fkv 上；
 *   name             命令行使用的名称（同时是结构体类型名）；
 *   register_address 起始保持寄存器地址（Modbus 映射用）；
 *   size             结构体字节数，读写长度必须完全一致，
 *                    映射时占用 (size + 1) / 2 个寄存器；
 *   to_json_stream   name##_to_json_stream（结构体 -> JSON stream）；
 *   from_json_stream name##_from_json_stream（JSON stream -> 结构体，
 *                    缺失字段填默认值）；
 *   flatten          name##_flatten（扁平化为连续字节）；
 *   unflatten        name##_unflatten（从连续字节还原）。
 */
typedef struct {
    const char *id;
    const char *name;
    uint16_t register_address;  // 寄存器地址
    uint16_t size;
    int (*to_json_stream)(const void *data, stream_t *out);
    bool (*from_json_stream)(void *data, stream_t *in);
    int (*flatten)(const void *data, void *buf, uint32_t cap);
    int (*unflatten)(void *data, const void *buf, uint32_t len);
} config_item_t;

/*
 * 注册一个由 struct.h 生成的配置类型（在函数内调用）：
 *
 *   STRUCT_DEFINE(my_cfg, MY_CFG)
 *   ...
 *   CFG_REGISTER(KEY_MY_CFG, my_cfg, 0x0100);
 *
 * addr 为该配置映射的起始保持寄存器地址；
 * 宏会生成静态的 config_item_t（保证生命周期），并登记到全局表；
 * 重复注册同一项返回 CONFIG_OK。注册后可用配置命令按 JSON 读写。
 */
#define CFG_REGISTER(id, name, addr) \
    do { \
        static const config_item_t s_cfg_item_##name = { \
            (id), #name, (uint16_t)(addr), (uint16_t)sizeof(name), \
            name##_to_json_stream, name##_from_json_stream, \
            name##_flatten, name##_unflatten \
        }; \
        (void)config_register(&s_cfg_item_##name); \
    } while (0)
/* 说明：id 需为静态生命周期字符串（通常直接传字符串字面量）。 */

/* 注册配置项：CONFIG_OK / CONFIG_ERR_PARAM（参数错、id/名称冲突）/ CONFIG_ERR_SIZE（表满） */
int config_register(const config_item_t *item);

/* 按名称查找；未注册返回 NULL */
const config_item_t *config_find(const char *name);

/* 已注册项数与按下标访问 */
uint32_t config_item_count(void);
const config_item_t *config_item_at(uint32_t index);

/*
 * 按 KV 键读写已注册配置项（必须先用 CFG_REGISTER 注册）：
 *   load：用 item->unflatten 从记录还原结构体，size 必须等于 item->size；
 *   save：用 item->flatten 把结构体编码后追加一条记录。
 * 目标结构体在 load 前需清零或已初始化（同 struct_unflatten 约定）。
 */
int config_load(const char *key, void *data, uint32_t size);
int config_save(const char *key, const void *data, uint32_t size);

/*
 * 原始字节读写（未注册的 blob，如网关二进制配置/JSON 文本）：
 *   load：最多读 cap 字节，*len 输出实际长度（可空）；
 *   save：按给定长度原样写入。
 */
int config_load_raw(const char *key, void *data, uint32_t cap, uint32_t *len);
int config_save_raw(const char *key, const void *data, uint32_t size);

/* 删除该键（不存在也算成功） */
int config_delete(const char *key);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_H */
