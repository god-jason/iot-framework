#ifndef CONFIG_H
#define CONFIG_H

/*
 * config.h - 配置存储（单例，存储后端由应用注入）
 * ============================================================================
 *
 * 本层只负责：
 *   - 配置类型注册（STRUCT_DEFINE 生成的结构体元信息）；
 *   - 按字符串键查找已注册项、长度校验与错误码归一。
 *
 * 序列化不再由本层处理：config_init() 注入的 set/get 回调接收
 * config_item_t，由应用决定编码方式（fkv flatten / 文件 JSON 等）。
 *
 * 用法：
 *   static const config_ops_t s_ops = { ... };
 *   config_init(&s_ops);
 *   my_cfg_t *cfg = config_load(KEY);      // ros_mem 分配
 *   ...
 *   ros_mem_free(cfg);
 *   config_save(KEY, &my_cfg, sizeof(my_cfg));
 */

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
 * 一个已注册的配置类型：
 *   id               KV 字符串键，记录以该键存放在 config_init 注入的后端；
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
 * 存储后端回调（由应用实现，config_init 只拷贝函数指针）。
 *
 * 类型化读写（set/get）：config 层传入已注册的 item，由应用自行序列化：
 *   set   ：从 data 写入；成功返回 CONFIG_OK；超长/空间不足返回 CONFIG_ERR_SIZE；
 *   get   ：返回 ros_mem_malloc 分配的 item->size 字节结构体（已填充），
 *           无记录或失败返回 NULL；config 层拷贝到调用方缓冲后负责释放。
 *
 * exists：1=存在，0=不存在，负值=错误；参数为已注册的 item。
 * delete：删除；不存在也算成功（返回 CONFIG_OK）。
 */
typedef struct {
    int (*set)(const config_item_t *item, const void *data);
    void *(*get)(const config_item_t *item);
    int (*exists)(const config_item_t *item);
    int (*delete)(const config_item_t *item);
} config_ops_t;

/*
 * 绑定存储后端。
 * 返回 CONFIG_OK 或 CONFIG_ERR_PARAM（参数非法）。
 */
int config_init(const config_ops_t *ops);

/* 检查指定键的配置是否存在：CONFIG_OK / CONFIG_NONE / 错误码 */
int config_check(const char *key);

/* ============================ 配置类型注册 ============================ */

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
 *   load：返回 ros_mem_malloc 的 item->size 字节结构体，无记录/失败
 *         返回 NULL；调用方用 ros_mem_free 释放；
 *   save：交给后端 set 写入（fkv 用 flatten，文件用 JSON 流）。
 */
void *config_load(const char *key);
int   config_save(const char *key, const void *data, uint32_t size);

/* 删除该键（不存在也算成功） */
int config_delete(const char *key);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_H */
