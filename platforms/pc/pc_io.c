/*
 * pc_io.c - 主机平台默认 stdio（stdin / stdout）的 ros_io 实现
 *
 * read 为非阻塞语义：
 *   - 交互终端：有按键才返回，一次返回 1 字节；
 *   - 管道 / 重定向：读到数据或 EOF；EOF 返回 -1，Shell 据此退出。
 * write 直接写 stdout 并立即 flush，保证与 log 输出顺序一致。
 */

#if defined(ROS_PLATFORM_PC)

#include "ros.h"
#include "common.h"

#include <stdio.h>

#if defined(_WIN32)
#include <conio.h>
#include <io.h>
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/select.h>
#endif

/* stdin 是否有数据可读（不阻塞） */
static bool pc_io_stdin_ready(void)
{
#if defined(_WIN32)
    if (_isatty(_fileno(stdin))) {
        return (_kbhit() != 0);
    }
    {
        /*
         * 管道：先探测可读字节数，别直接 read——Windows 的 _read 在空管道上
         * 会阻塞，而 PC 移植是单线程 ucontext 调度，阻塞整个进程会让会话
         * 任务（roshell_io 等）永远得不到执行机会。
         */
        HANDLE h = (HANDLE)_get_osfhandle(_fileno(stdin));
        DWORD avail = 0U;

        if (h != INVALID_HANDLE_VALUE &&
            PeekNamedPipe(h, NULL, 0U, NULL, &avail, NULL)) {
            return (avail > 0U);
        }
        return true;            /* 文件重定向 / 其它句柄：交给 read 判定 EOF */
    }
#else
    fd_set rfds;
    struct timeval tv;

    FD_ZERO(&rfds);
    FD_SET(STDIN_FILENO, &rfds);
    tv.tv_sec = 0;
    tv.tv_usec = 0;
    return (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0);
#endif
}

static int pc_io_read(stream_t *io, void *buf, uint32_t len,
                      uint32_t timeout_ms)
{
    (void)io;
    (void)timeout_ms;               /* 主机 stdio 始终非阻塞探测 */
    if (buf == NULL || len == 0U) {
        return -1;
    }
    if (!pc_io_stdin_ready()) {
        return 0;
    }
#if defined(_WIN32)
    if (_isatty(_fileno(stdin))) {
        int c = _getch();

        if (c == 0 || c == 0xE0) {
            (void)_getch();     /* 方向键 / 功能键：吞掉扫描码 */
            return 0;
        }
        /* 控制台用 _getch 取键，内核不回显：这里补回显，并把回车统一成 '\n'。
         * 与 pc_uart 的 stdin 处理保持一致，否则 terminal_tick 等不到行结束符。 */
        if (c == '\r') {
            (void)fputs("\r\n", stdout);
            (void)fflush(stdout);
            ((unsigned char *)buf)[0] = (unsigned char)'\n';
            return 1;
        }
        if (c == '\b') {
            (void)fputs("\b \b", stdout);
            (void)fflush(stdout);
        } else if (c >= 32 && c < 127) {
            (void)fputc(c, stdout);
            (void)fflush(stdout);
        }
        ((unsigned char *)buf)[0] = (unsigned char)c;
        return 1;
    }
    {
        HANDLE h = (HANDLE)_get_osfhandle(_fileno(stdin));
        DWORD avail = 0U;
        int n;

        /*
         * 只读"当前确实可用"的字节数：请求超过可用时，Windows 的 _read 可能
         * 一直等到凑满（协作式调度下等于整进程卡死），rz 收 1KB 包就会卡住。
         */
        if (h != INVALID_HANDLE_VALUE &&
            PeekNamedPipe(h, NULL, 0U, NULL, &avail, NULL)) {
            if (avail == 0U) {
                return 0;
            }
            if (len > avail) {
                len = avail;
            }
        }
        n = _read(_fileno(stdin), buf, (unsigned int)len);
        return (n > 0) ? n : -1;        /* 0 = EOF */
    }
#else
    {
        static bool nonblock;
        ssize_t n;

        if (!nonblock) {
            /* 管道在无数据时会阻塞，置为非阻塞避免卡住协作式调度器 */
            (void)fcntl(STDIN_FILENO, F_SETFL,
                        fcntl(STDIN_FILENO, F_GETFL, 0) | O_NONBLOCK);
            nonblock = true;
        }
        n = read(STDIN_FILENO, buf, (size_t)len);
        if (n > 0) {
            return (int)n;
        }
        if (n == 0) {
            return -1;              /* EOF */
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        return -1;
    }
#endif
}

static int pc_io_write(stream_t *io, const void *buf, uint32_t len)
{
    (void)io;
    if (buf == NULL) {
        return -1;
    }
    if (len == 0U) {
        return 0;
    }
    if (fwrite(buf, 1U, (size_t)len, stdout) != (size_t)len) {
        return -1;
    }
    (void)fflush(stdout);
    return (int)len;
}

static int pc_io_close(stream_t *io)
{
    (void)io;
    (void)fflush(stdout);
    return 0;
}

stream_t *ros_io_platform_default(void)
{
    static stream_t io;

    io.read = pc_io_read;
    io.write = pc_io_write;
    io.close = pc_io_close;
    io.user = NULL;
    return &io;
}

/* ros_init() 调用：把主机标准输入输出注册为默认 stdio */
void ros_io_platform_init(void)
{
    ros_io_set_default(ros_io_platform_default());
}

#endif /* ROS_PLATFORM_PC */
