/*
 * app_gateway.c - PC Shell 的采集网关服务
 *
 * 网关加载/采集/上报全部在 src/gateway 内完成，本文件负责：
 *   - 启动本机 Modbus RTU 从站模拟器（TCP 65501，对应 uart1），
 *     让 PC 上的网关有真实链路可采集；
 *   - 启动网关服务并持续轮询；
 *   - 启动后做一次自检：等待设备上线、校验采集值并打印 PASS/FAIL，
 *     自检结束后不停机，采集任务继续周期运行；
 *   - 注册 gws 调试命令。
 */

#include "app_gateway.h"

#include "gateway.h"
#include "log.h"
#include "strings.h"
#include "command.h"
#include "modbus.h"
#include "ros.h"

#include <string.h>

/* ============================== 本机从站模拟器 ============================== */

#define GW_SIM_PORT        65501
#define GW_SIM_FRAME_MAX   64U
#define GW_SIM_STACK       3072U
#define GW_SIM_PRIO        4U

#if defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET gw_sock_t;
#define GW_SOCK_INVALID   INVALID_SOCKET
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
typedef int gw_sock_t;
#define GW_SOCK_INVALID   (-1)
#endif

static gw_sock_t      s_listen = GW_SOCK_INVALID;
static ros_task_t     s_sim_task;
static uint8_t        s_sim_stack[GW_SIM_STACK];
static bool           s_init_done;
static uint8_t        s_gw_running;

static bool gw_sock_ready(void)
{
#if defined(_WIN32)
    static bool ready;

    if (!ready) {
        WSADATA d;

        if (WSAStartup(MAKEWORD(2, 2), &d) == 0) {
            ready = true;
        }
    }
    return ready;
#else
    return true;
#endif
}

static bool gw_sock_would_block(void)
{
#if defined(_WIN32)
    return (WSAGetLastError() == WSAEWOULDBLOCK);
#else
    return (errno == EAGAIN || errno == EWOULDBLOCK);
#endif
}

static void gw_sock_close(gw_sock_t s)
{
#if defined(_WIN32)
    (void)closesocket(s);
#else
    (void)close(s);
#endif
}

static void gw_sock_set_nonblock(gw_sock_t s)
{
#if defined(_WIN32)
    u_long mode = 1U;

    (void)ioctlsocket(s, FIONBIO, &mode);
#else
    int fl = fcntl(s, F_GETFL, 0);

    (void)fcntl(s, F_SETFL, fl | O_NONBLOCK);
#endif
}

/* 模拟寄存器：product_id = 1（地址见 gw/1.json） */
static uint16_t gw_sim_float_word(float value, bool high)
{
    uint32_t bits;

    memcpy(&bits, &value, sizeof(bits));
    return high ? (uint16_t)(bits >> 16) : (uint16_t)(bits & 0xFFFFU);
}

static uint16_t gw_sim_register(uint8_t slave, uint16_t reg)
{
    switch (reg) {
    case 0U:  return (uint16_t)(250U + slave);          /* 25.0 / 25.1 */
    case 1U:  return 600U;                              /* 60.0 */
    case 2U:  return gw_sim_float_word(220.5f, false);  /* voltage LE */
    case 3U:  return gw_sim_float_word(220.5f, true);
    case 4U:  return gw_sim_float_word(1.25f, false);   /* current LE */
    case 5U:  return gw_sim_float_word(1.25f, true);
    case 8U:  return 1U;                                /* relay bit0 */
    case 9U:  return 3U;                                /* status */
    default:  return 0U;
    }
}

/* 构造应答：req 为 8 字节的 0x03 请求；CRC 错返回 0 */
static uint32_t gw_sim_response(uint8_t *out, const uint8_t *req)
{
    uint8_t  slave = req[0];
    uint8_t  fc    = req[1];
    uint16_t addr  = (uint16_t)(((uint16_t)req[2] << 8) | req[3]);
    uint16_t count = (uint16_t)(((uint16_t)req[4] << 8) | req[5]);
    uint16_t crc   = (uint16_t)(req[6] | ((uint16_t)req[7] << 8));
    uint32_t n = 0U;
    uint16_t i;

    if (modbus_crc16(req, 6U) != crc) {
        return 0U;
    }

    out[n++] = slave;
    if (fc != MODBUS_FC_READ_HOLDING_REGS) {
        out[n++] = (uint8_t)(fc | 0x80U);
        out[n++] = 0x01U;                       /* illegal function */
    } else if (count == 0U || count > 125U) {
        out[n++] = (uint8_t)(fc | 0x80U);
        out[n++] = 0x03U;                       /* illegal data value */
    } else {
        out[n++] = fc;
        out[n++] = (uint8_t)(count * 2U);
        for (i = 0U; i < count; i++) {
            uint16_t v = gw_sim_register(slave, (uint16_t)(addr + i));

            out[n++] = (uint8_t)(v >> 8);
            out[n++] = (uint8_t)(v & 0xFFU);
        }
    }

    crc = modbus_crc16(out, n);
    out[n++] = (uint8_t)(crc & 0xFFU);
    out[n++] = (uint8_t)(crc >> 8);
    return n;
}

static void gw_sim_send(gw_sock_t s, const uint8_t *data, uint32_t len)
{
    uint32_t off = 0U;

    while (off < len) {
        int n = send(s, (const char *)data + off, (int)(len - off), 0);

        if (n > 0) {
            off += (uint32_t)n;
            continue;
        }
        if (n < 0 && gw_sock_would_block()) {
            ros_sleep_ms(1U);
            continue;
        }
        break;
    }
}

/* 从站任务：accept + 解析 8 字节 RTU 请求 + 应答 */
static void gw_sim_task(void *arg)
{
    uint8_t buf[GW_SIM_FRAME_MAX];
    uint32_t len = 0U;
    gw_sock_t cli = GW_SOCK_INVALID;

    (void)arg;

    for (;;) {
        if (cli == GW_SOCK_INVALID) {
            struct sockaddr_in addr;
#if defined(_WIN32)
            int alen = (int)sizeof(addr);
#else
            socklen_t alen = (socklen_t)sizeof(addr);
#endif

            cli = accept(s_listen, (struct sockaddr *)&addr, &alen);
            if (cli == GW_SOCK_INVALID) {
                ros_sleep_ms(2U);
                continue;
            }
            gw_sock_set_nonblock(cli);
            len = 0U;
        }

        {
            uint8_t tmp[128];
            int n = recv(cli, (char *)tmp, (int)sizeof(tmp), 0);

            if (n > 0) {
                if (len + (uint32_t)n > sizeof(buf)) {
                    len = 0U;                   /* 溢出：丢弃 */
                }
                memcpy(&buf[len], tmp, (size_t)n);
                len += (uint32_t)n;
            } else if (n == 0) {
                gw_sock_close(cli);
                cli = GW_SOCK_INVALID;
                continue;
            } else if (!gw_sock_would_block()) {
                gw_sock_close(cli);
                cli = GW_SOCK_INVALID;
                continue;
            }
        }

        while (len >= 8U) {
            uint8_t out[GW_SIM_FRAME_MAX];
            uint32_t out_len = gw_sim_response(out, buf);

            if (out_len > 0U) {
                gw_sim_send(cli, out, out_len);
            }
            memmove(buf, &buf[8], len - 8U);
            len -= 8U;
        }

        ros_sleep_ms(1U);
    }
}

/* 启动模拟器（幂等）；监听 127.0.0.1:65501 */
static int gw_sim_start(void)
{
    struct sockaddr_in addr;

    if (s_listen != GW_SOCK_INVALID) {
        return 0;
    }
    if (!gw_sock_ready()) {
        return -1;
    }

    s_listen = socket(AF_INET, SOCK_STREAM, 0);
    if (s_listen == GW_SOCK_INVALID) {
        return -1;
    }
#if !defined(_WIN32)
    {
        int on = 1;

        (void)setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, (const char *)&on,
                         (int)sizeof(on));
    }
    /* Windows 不设 SO_REUSEADDR：65501 已被外部模拟器占用时让 bind 失败，
     * 应用自动改用外部从站（gw/modbus_slave.py）。 */
#endif

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(GW_SIM_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(s_listen, (struct sockaddr *)&addr, (int)sizeof(addr)) != 0 ||
        listen(s_listen, 1) != 0) {
        gw_sock_close(s_listen);
        s_listen = GW_SOCK_INVALID;
        return -1;
    }
    gw_sock_set_nonblock(s_listen);

    if (ros_task_create(&s_sim_task, "gw_sim", GW_SIM_PRIO,
                        gw_sim_task, NULL,
                        s_sim_stack, sizeof(s_sim_stack)) != ROS_OK) {
        gw_sock_close(s_listen);
        s_listen = GW_SOCK_INVALID;
        return -1;
    }
    return 0;
}

/* ============================== 启动自检 ============================== */

#define GW_CHECK_TRIES     200      /* 最长等待 20s：设备上线 */
#define GW_CHECK_WAIT_MS   100U
#define GW_CHECK_STACK     4096U
#define GW_CHECK_PRIO      4U

static ros_task_t s_check_task;
static uint8_t    s_check_stack[GW_CHECK_STACK];

static float gw_value_float(const gateway_dev_t *dev, const char *key,
                            bool *found)
{
    value_t *v = gateway_dev_value((gateway_dev_t *)dev, key);

    *found = (v != NULL);
    if (v == NULL) {
        return 0.0f;
    }
    if (v->value.type == VAR_INT32) {
        return (float)v->value.value.i32;
    }
    if (v->value.type == VAR_FLOAT32) {
        return v->value.value.f32;
    }
    return 0.0f;
}

static int gw_milli(float v)
{
    double scaled = (double)v * 1000.0;

    return (int)((scaled >= 0.0) ? (scaled + 0.5) : (scaled - 0.5));
}

/* 校验一个属性：不一致时打印实际值与期望值 */
static bool gw_check(const gateway_dev_t *dev, const char *key,
                     int expect_milli, int tol_milli)
{
    bool found = false;
    float v = gw_value_float(dev, key, &found);
    int got = gw_milli(v);
    int diff = got - expect_milli;

    if (diff < 0) {
        diff = -diff;
    }
    if (!found || diff > tol_milli) {
        LOG_W("gw", "selftest %s.%s=%d.%03d expect %d.%03d",
              dev->base.id, key, got / 1000, got % 1000,
              expect_milli / 1000, expect_milli % 1000);
        return false;
    }
    return true;
}

/*
 * 主站从站地址来自链路/协议配置（modbus 默认 1），协议层不按设备切换，
 * 因此同链路设备读到的是同一组寄存器值。
 */
static bool gw_check_device(const gateway_dev_t *dev)
{
    bool ok = true;

    if (dev == NULL) {
        LOG_W("gw", "selftest device missing");
        return false;
    }
    ok = gw_check(dev, "temperature", 25100, 2) && ok;
    ok = gw_check(dev, "humidity", 60000, 2) && ok;
    ok = gw_check(dev, "voltage", 220500, 2) && ok;
    ok = gw_check(dev, "current", 1250, 2) && ok;
    ok = gw_check(dev, "status", 3000, 1) && ok;
    return ok;
}

/*
 * 自检任务：只观察采集任务的轮询结果，不主动发起读写，
 * 避免与采集任务共用主站上下文造成从站地址切换竞争。
 */
static void gw_check_task(void *arg)
{
    gateway_dev_t *d1 = NULL;
    gateway_dev_t *d2 = NULL;
    int i;
    bool ok;

    (void)arg;

    for (i = 0; i < GW_CHECK_TRIES; i++) {
        d1 = gateway_device_find("meter-1");
        d2 = gateway_device_find("meter-2");
        if (d1 != NULL && d2 != NULL && d1->online && d2->online &&
            d1->value_count > 0U && d2->value_count > 0U) {
            break;
        }
        ros_sleep_ms(GW_CHECK_WAIT_MS);
    }

    if (d1 == NULL || d2 == NULL || !d1->online || !d2->online) {
        LOG_W("gw", "selftest FAIL: devices not online");
    } else {
        ok = gw_check_device(d1);
        ok = gw_check_device(d2) && ok;
        if (ok) {
            LOG_I("gw", "selftest PASS: meter-1/meter-2 values ok");
        } else {
            LOG_W("gw", "selftest FAIL: value mismatch");
        }
    }
    /* 自检结束不停机：网关采集任务继续周期轮询 */
}

/* ============================== 服务启停 ============================== */

bool app_gateway_running(void)
{
    return (s_gw_running != 0U);
}

int app_gateway_start(void)
{
    int rc;

    rc = gateway_init();
    if (rc != GATEWAY_OK) {
        LOG_E("gateway", "init failed (%d)", rc);
        return -1;
    }
    rc = gateway_load();
    if (rc != GATEWAY_OK && rc != GATEWAY_ERR_MODEL) {
        LOG_E("gateway", "load failed (%d)", rc);
        return -1;
    }
    rc = gateway_start();
    if (rc != GATEWAY_OK) {
        LOG_E("gateway", "start failed (%d)", rc);
        return -1;
    }
    s_gw_running = 1U;
    LOG_I("gateway", "service started (dir=%s)", GATEWAY_DEFAULT_DIR);
    return 0;
}

void app_gateway_stop(void)
{
    gateway_stop();
    s_gw_running = 0U;
}

/*
 * app_gateway_init - 系统启动入口
 *   1. 先监听 65501，保证 uart1（TCP 客户端）能连上；
 *   2. 启动网关服务，采集任务开始持续轮询；
 *   3. 启动一次性自检任务（只打印结果，不停机）。
 */
int app_gateway_init(void)
{
    int rc;

    if (s_init_done) {
        return 0;
    }

    if (gw_sim_start() != 0) {
        LOG_W("gateway", "simulator listen %u failed", GW_SIM_PORT);
    }
    rc = app_gateway_start();
    if (rc != 0) {
        return rc;
    }

    if (ros_task_create(&s_check_task, "gw_check", GW_CHECK_PRIO,
                        gw_check_task, NULL,
                        s_check_stack, sizeof(s_check_stack)) != ROS_OK) {
        LOG_W("gateway", "selftest task create failed");
    }

    s_init_done = true;
    return 0;
}

void app_gateway_deinit(void)
{
    gateway_unload();
    s_gw_running = 0U;
}

/* ============================== 命令 ============================== */

static int cmd_gws(cmd_ctx_t *ctx, const char *args)
{
    char abuf[128];
    char *argv[4];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 4);
    const char *sub = (argc >= 1) ? argv[0] : NULL;

    if (sub == NULL || str_icmp(sub, "status")) {
        char buf[256];

        (void)gateway_status(buf, sizeof(buf));
        cmd_printf(ctx, "%s\n", buf);
        return 0;
    }
    if (str_icmp(sub, "start")) {
        if (app_gateway_start() != 0) {
            cmd_printf(ctx, "gws: start failed\n");
            return -1;
        }
        cmd_printf(ctx, "gws: started\n");
        return 0;
    }
    if (str_icmp(sub, "stop")) {
        app_gateway_stop();
        cmd_printf(ctx, "gws: stopped\n");
        return 0;
    }
    cmd_printf(ctx, "usage: gws [start|stop|status]\n");
    return -1;
}

static const cmd_t s_gws_def = {
    "gws", "gateway service: start/stop/status",
    cmd_gws, NULL, NULL, NULL, NULL
};

int app_gateway_register(void)
{
    static bool ready;

    if (ready) {
        return 0;
    }
    ready = true;
    return (cmd_register(&s_gws_def) == 0) ? 0 : -1;
}
