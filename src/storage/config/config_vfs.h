#ifndef CONFIG_VFS_H
#define CONFIG_VFS_H

/*
 * config_vfs.h - src/storage/config 的 VFS JSON 存储后端
 *
 * 把配置项写成 "<dir>/<key>.json"，读取时通过 JSON 流反序列化。
 * 调用前 VFS 必须已挂载（如 apps/shell 的 fs_pc_init）。
 */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 绑定 VFS 后端；dir 为配置目录，NULL/空串使用 "/cfg"。
 * 返回 0 成功；负值表示参数非法或目录过长。
 */
int config_vfs_init(const char *dir);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_VFS_H */
