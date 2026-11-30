-- src/app/xmake.lua - app_main 弱定义与退出码
-- version.c 由各 apps/<name> 目标单独编译：PROJECT/VERSION/PLATFORM 需要按应用注入
ros_object("ros-app", { scope = "both", files = { "*.c" }, exclude = { "version.c" } })
