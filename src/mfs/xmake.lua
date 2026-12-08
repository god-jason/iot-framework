-- src/mfs/xmake.lua - MFS（原 ROFS）日志结构文件系统
-- 由 src/fs/fs_mfs.c 中的适配层挂载到 VFS（src/fs）。
ros_object("ros-mfs", { scope = "both", files = { "*.c" } })
