#ifndef CONFIG_FS_H
#define CONFIG_FS_H

/*
 * config_fs.h - src/config 的文件系统 JSON 存储后端
 *
 * 把配置项写成 "<dir>/<key>.json"，读取时通过 JSON 流反序列化。
 * 调用前文件系统必须已挂载（如 apps/shell 的 fs_pc_init）。
 */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * 绑定文件系统后端；dir 为配置目录，NULL/空串使用 "/cfg"。
 * 返回 0 成功；负值表示参数非法或目录过长。
 */
int config_fs_init(const char *dir);

#ifdef __cplusplus
}
#endif

#endif /* CONFIG_FS_H */
