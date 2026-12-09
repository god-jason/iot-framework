/*
 * thing_device.c - 设备实体
 *
 * device_t / devices_t 的默认值、JSON、var 与描述表访问器
 * 均由 STRUCT_DEFINE 在 thing_device.h 中生成；这里保留独立编译单元，
 * 方便后续放置设备级辅助函数。
 */

#include "thing_device.h"
