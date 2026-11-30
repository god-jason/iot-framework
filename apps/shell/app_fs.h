#ifndef APP_FS_H
#define APP_FS_H

/*
 * app_fs.h - PC Shell 的文件系统后端（基于当前目录）
 *
 * 把主机上的一个真实目录挂载成 VFS 根目录 "/"：
 *   - 上层（ls/cat/put、网关的 links.json/devices.json/物模型）看到的
 *     "/gw/links.json" 就是磁盘上的 <root>/gw/links.json；
 *   - 配置与数据都落在当前工作目录里，改完直接用编辑器查看，
 *     也能被别的进程（Python、抓包脚本）同时读取。
 *
 * 旧实现（把 MFS 镜像映射到 mfs.img）保留在 app_fs.c.bak / app_fs.h.bak。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 挂载根目录：NULL 或 "." 表示当前工作目录 */
#define APP_FS_ROOT_CWD     "."

/*
 * 挂载文件系统（把 root 目录挂到 VFS 根 "/"）。
 * root 为 NULL 时使用当前工作目录。
 * 返回 0 成功，-1 失败。
 */
int app_fs_init(const char *root);

/* 卸载文件系统 */
void app_fs_deinit(void);

/* 文件系统是否已就绪 */
int app_fs_ready(void);

/* 物理根目录（挂载后返回实际使用的路径） */
const char *app_fs_root(void);

#ifdef __cplusplus
}
#endif

#endif /* APP_FS_H */
