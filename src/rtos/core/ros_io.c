/*
 * ros_io.c - 默认 stdio 的解析
 *
 * 默认 stdio 的解析顺序：
 *   当前任务绑定的 io → 全局默认 io（平台在 ros_init 中初始化）
 *   → 内置 null io（丢弃输出、无输入）。
 *
 * 读写与格式化主体在 src/utils/stream/stream.c（stream_* 系列）；
 * 本文件保留 stdio 选择逻辑，以及 ros_printf / ros_scanf 两个变参薄封装。
 */

#include "ros_io.h"
#include "ros_task.h"
#include "ros_sched.h"
#include "ros_mutex.h"
#include "ros_port.h"
#include "ros_wait.h"


static stream_t *s_default_io;

/* 全局 IO 串行锁（同任务可重入） */
static ros_mutex_t s_io_mutex;
static ros_task_t *s_io_owner;
static uint32_t    s_io_depth;
static bool        s_io_ready;

void ros_io_lock(void)
{
    ros_task_t *cur = ros_current_task;

    if (cur == NULL) {
        return;                         /* 调度器未启动：无并发 */
    }
    if (s_io_owner == cur) {
        s_io_depth++;
        return;
    }
    if (!s_io_ready) {
        ros_port_critical_enter();
        if (!s_io_ready && ros_mutex_init(&s_io_mutex) == ROS_OK) {
            s_io_ready = true;
        }
        ros_port_critical_exit();
    }
    if (!s_io_ready) {
        return;
    }
    (void)ros_mutex_lock(&s_io_mutex, ROS_TIMEOUT_FOREVER);
    s_io_owner = cur;
    s_io_depth = 1U;
}

void ros_io_unlock(void)
{
    if (s_io_owner == NULL || s_io_owner != ros_current_task) {
        return;
    }
    if (s_io_depth > 1U) {
        s_io_depth--;
        return;
    }
    s_io_depth = 0U;
    s_io_owner = NULL;
    (void)ros_mutex_unlock(&s_io_mutex);
}

static int null_read(stream_t *io, void *buf, uint32_t len,
                     uint32_t timeout_ms)
{
    (void)io;
    (void)buf;
    (void)len;
    (void)timeout_ms;
    return 0;
}

static int null_write(stream_t *io, const void *buf, uint32_t len)
{
    (void)io;
    (void)buf;
    return (int)len;
}

static int null_close(stream_t *io)
{
    (void)io;
    return 0;
}

static stream_t s_null_io = {
    .read = null_read,
    .write = null_write,
    .close = null_close,
    .user = NULL,
};

/* 平台未实现时的弱默认（保持 null io） */
__attribute__((weak)) stream_t *ros_io_platform_default(void)
{
    return &s_null_io;
}

__attribute__((weak)) void ros_io_platform_init(void)
{
}

void ros_io_set_default(stream_t *io)
{
    s_default_io = (io != NULL) ? io : &s_null_io;
}

stream_t *ros_io_default(void)
{
    if (s_default_io == NULL) {
        stream_t *p = ros_io_platform_default();

        s_default_io = (p != NULL) ? p : &s_null_io;
    }
    return s_default_io;
}

stream_t *ros_stdio(void)
{
    if (ros_current_task != NULL && ros_current_task->stdio != NULL) {
        return ros_current_task->stdio;
    }
    return ros_io_default();
}

int ros_stdio_set(stream_t *io)
{
    if (ros_current_task == NULL) {
        return -1;
    }
    ros_current_task->stdio = (io != NULL) ? io : ros_io_default();
    return 0;
}

stream_t *ros_io_null(void)
{
    return &s_null_io;
}

/* ============================== stdio 风格变参封装 ============================== */

/* 固定使用 ros_stdio()（当前任务 stdio，未绑定则默认），转发到 stream 变参实现 */
int ros_printf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vprintf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}

int ros_scanf(const char *fmt, ...)
{
    va_list ap;
    int n;

    va_start(ap, fmt);
    n = stream_vscanf(ros_stdio(), fmt, ap);
    va_end(ap);
    return n;
}
