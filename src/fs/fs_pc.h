#ifndef FS_PC_H
#define FS_PC_H

/*
 * fs_pc.h - PC 平台的宿主目录文件系统后端
 *
 * 把主机上的目录（默认 files）挂载到指定 VFS 挂载点（默认 "/"）：
 *   - 上层看到的 "/links.json" 就是磁盘上的 files/links.json；
 *   - 配置文件存 files/cfg/，网关数据库 json 存在 files 根目录；
 *   - 目录内容可直接用编辑器修改，也能被 Python 等其它进程同时读取。
 */

#ifdef __cplusplus
extern "C" {
#endif

/* 默认宿主根目录 */
#ifndef FS_PC_ROOT_DIR
#define FS_PC_ROOT_DIR      "files"
#endif

/* 默认挂载点 */
#ifndef FS_PC_MOUNT
#define FS_PC_MOUNT         "/"
#endif

typedef struct {
    const char *mount;      /* VFS 挂载点，NULL/空串使用 "/" */
    const char *root;       /* 宿主根目录，NULL/空串使用 FS_PC_ROOT_DIR */
} fs_pc_cfg_t;

/*
 * 挂载文件系统；cfg 为 NULL 时使用默认挂载点和 "files" 目录。
 * 返回 0 成功，-1 失败。
 */
int fs_pc_init(const fs_pc_cfg_t *cfg);

/* 卸载文件系统 */
void fs_pc_deinit(void);

/* 文件系统是否已就绪：0=就绪，-1=未挂载 */
int fs_pc_ready(void);

/* 物理根目录（挂载后返回实际使用的路径） */
const char *fs_pc_root(void);

#ifdef __cplusplus
}
#endif

#endif /* FS_PC_H */
