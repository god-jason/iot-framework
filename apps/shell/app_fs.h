#ifndef APP_FS_H
#define APP_FS_H

/*
 * app_fs.h - PC Shell 的文件系统后端（基于主机目录）
 *
 * 把主机上的 files 目录挂载成 VFS 根目录 "/"：
 *   - 上层（ls/cat/put、网关的 links.json/devices.json/物模型、配置）
 *     看到的 "/links.json" 就是磁盘上的 files/links.json；
 *   - 配置文件存 files/cfg/（如 files/cfg/master.json），
 *     网关数据库 json 存在 files 根目录，
 *     改完直接用编辑器查看，也能被别的进程（Python、抓包脚本）同时读取。
 *
 * 旧实现（把 MFS 镜像映射到 mfs.img）保留在 app_fs.c.bak / app_fs.h.bak。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 挂载根目录：PC 平台测试用的文件系统目录 */
#define APP_FS_ROOT_DIR     "files"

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
