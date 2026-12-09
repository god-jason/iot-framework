/*
 * ml307_cmd.c - ML307(4G) 模组命令
 *
 * 由应用通过 ml307_set_uart() 绑定串口后，命令首次执行时惰性初始化
 * AT 引擎、模组握手与 net 后端。
 *
 * 默认不注册命令；需要时由应用显式调用 ml307_cmd_register()。
 */

#include "ml307_cmd.h"

#include "ros.h"
#include "command.h"
#include "at.h"
#include "ml307.h"
#include "net.h"
#include "http.h"
#include "mqtt.h"
#include "common.h"

#include <string.h>

#define DEMO_MQTT_HOST          "broker.emqx.io"
#define DEMO_MQTT_PORT          1883U
#define DEMO_MQTT_TOPIC         "robotos/f407ve/status"
#define DEMO_MQTT_CLIENT_ID     "robotos-f407ve"

#define DEMO_HTTP_URL           "http://www.example.com/"
#define DEMO_TCP_HOST           "www.baidu.com"
#define DEMO_TCP_PORT           80U
#define DEMO_PING_HOST          "www.baidu.com"

static mqtt_client_t s_mqtt;

/* ------------------------------------------------------------- SIM 与信号 */

/*
 * 打印 SIM 与模组信息（ICCID/IMEI/IMSI/CSQ/注册状态/IP）。
 * 返回：恒为 0；单项查询失败以 "n/a" 显示，不影响整体结果。
 */
static int run_sim(void)
{
    char buf[64];
    int16_t csq = 0;
    int16_t ber = 0;

    ros_puts("--- SIM / module info ---");
    if (ml307_get_iccid(buf, sizeof(buf)) == 0) {
        ros_printf("iccid : %s\n", buf);
    } else {
        ros_puts("iccid : n/a");
    }
    if (ml307_get_imei(buf, sizeof(buf)) == 0) {
        ros_printf("imei  : %s\n", buf);
    } else {
        ros_puts("imei  : n/a");
    }
    if (ml307_get_imsi(buf, sizeof(buf)) == 0) {
        ros_printf("imsi  : %s\n", buf);
    } else {
        ros_puts("imsi  : n/a");
    }
    if (ml307_get_csq(&csq, &ber) == 0) {
        ros_printf("csq   : %d, ber=%d\n", (int)csq, (int)ber);
    } else {
        ros_puts("csq   : n/a");
    }
    ros_printf("reg   : %s\n", ml307_network_is_registered() ? "registered"
                                                             : "not registered");
    if (ml307_get_ip(buf, sizeof(buf)) == 0) {
        ros_printf("ip    : %s\n", buf);
    } else {
        ros_puts("ip    : n/a");
    }
    return 0;
}

/* ------------------------------------------------------------------- ping */

/*
 * ping 单包结果回调（由 net_ping 在解析 AT 回包时调用）。
 * 参数：seq - 序号；rtt_ms - 往返时延；ok - 是否收到应答；user - 未使用。
 * 说明：回调发生在 net_ping 阻塞等待期间，避免做耗时操作。
 */
static void demo_ping_reply(uint32_t seq, uint32_t rtt_ms, bool ok, void *user)
{
    (void)user;
    if (ok) {
        ros_printf("ping: seq=%u time=%u ms\n", (unsigned)seq, (unsigned)rtt_ms);
    } else {
        ros_printf("ping: seq=%u timeout\n", (unsigned)seq);
    }
}

/*
 * 执行 ping 演示。模组 MPING 直接接受域名，内部自行解析，无需先做 DNS。
 * 参数：host - 目标主机/域名；count - 发包数。
 * 返回：0 至少收到一个应答；-1 net_ping 失败或全部超时。
 */
static int run_ping(const char *host, uint32_t count)
{
    net_ping_stat_t stat;
    int rc;

    ros_printf("--- PING %s ---\n", host);
    memset(&stat, 0, sizeof(stat));
    /* 模组 MPING 直接接受域名，内部自行解析，无需先做 DNS */
    rc = net_ping(host, count, 1000U, 1000U, demo_ping_reply, NULL, &stat);
    if (rc != NET_OK) {
        ros_printf("ping: failed (%d)\n", rc);
        return -1;
    }
    ros_printf("ping: sent=%u recv=%u min/avg/max=%u/%u/%u ms\n",
               (unsigned)stat.sent, (unsigned)stat.received,
               (unsigned)stat.min_ms, (unsigned)stat.avg_ms,
               (unsigned)stat.max_ms);
    return (stat.received != 0U) ? 0 : -1;
}

/* ------------------------------------------------------------------- http */

/*
 * HTTP 响应体回调：最多打印前 160 字节，够验证链路与状态码。
 * 参数：data/len - 本次收到的数据；user - 指向剩余可打印字节数。
 * 返回：1 表示已够量，请求中止接收；0 表示继续接收。
 * 说明：非 0 返回值会被 HTTP 层解释为“主动中止”，不是错误。
 */
static int http_show(const uint8_t *data, uint32_t len, void *user)
{
    uint32_t *left = (uint32_t *)user;
    uint32_t n = len;

    if (n > *left) {
        n = *left;
    }
    if (n > 0U) {
        ros_printf("%.*s", (int)n, (const char *)data);
    }
    *left -= n;
    return (*left == 0U) ? 1 : 0;    /* 非 0：中止接收 */
}

/*
 * 执行 HTTP GET 演示并打印状态码/长度/类型。
 * 参数：url - 完整 URL。
 * 返回：0 状态码为 200；-1 请求失败或状态码非 200。
 */
static int run_http(const char *url)
{
    http_response_t rsp;
    uint32_t left = 160U;
    int rc;

    ros_printf("--- HTTP GET %s ---\n", url);
    memset(&rsp, 0, sizeof(rsp));
    rc = http_get(url, NULL, 0U, &rsp, http_show, &left, 30000U);
    if (rc != NET_OK) {
        ros_printf("http: failed (%d)\n", rc);
        return -1;
    }
    ros_printf("\nhttp: status=%d len=%u type=%s\n", rsp.status,
               (unsigned)rsp.content_length,
               (rsp.content_type[0] != '\0') ? rsp.content_type : "-");
    return (rsp.status == 200) ? 0 : -1;
}

/* -------------------------------------------------------------- TCP (net) */

/*
 * TCP 收发演示：连接后发 HEAD 请求，读一次响应并打印状态行。
 * 参数：host - 主机名；port - 端口（net 模块内部完成 DNS 与连接）。
 * 返回：0 成功收到数据；-1 连接/发送/接收失败。
 * 说明：接收缓冲 96 字节，只取第一行（截到 CR/LF 前）用于显示。
 */
static int run_net(const char *host, uint16_t port)
{
    net_sock_t sock;
    uint8_t rx[96];
    char req[96];
    int n;
    uint32_t i;

    ros_printf("--- TCP %s:%u ---\n", host, (unsigned)port);
    if (net_open(&sock, NET_TCP, host, port, 15000U) != NET_OK) {
        ros_puts("net: open failed");
        return -1;
    }
    (void)str_printf(req, sizeof(req), "HEAD / HTTP/1.0\r\nHost: %s\r\n\r\n", host);
    if (net_send(&sock, req, (uint32_t)strlen(req)) <= 0) {
        ros_puts("net: send failed");
        (void)net_close(&sock);
        return -1;
    }
    n = net_recv(&sock, rx, sizeof(rx), 8000U);
    if (n <= 0) {
        ros_printf("net: recv %s (%d)\n", (n == 0) ? "timeout" : "error", n);
        (void)net_close(&sock);
        return -1;
    }
    for (i = 0U; i < (uint32_t)n; i++) {
        if (rx[i] == '\r' || rx[i] == '\n') {
            break;
        }
    }
    ros_printf("net: rx %d bytes, status=[%.*s]\n", n, (int)i, (const char *)rx);
    (void)net_close(&sock);
    return 0;
}

/* ------------------------------------------------------------------- mqtt */

/*
 * MQTT 下行消息回调：以 "topic = payload" 形式打印。
 * 参数：topic/payload/len - 消息内容；user - 未使用。
 * 说明：在 mqtt_poll 的解析过程中调用；payload 不保证以 '\0' 结尾，
 *       因此用 "%.*s" 限定长度打印。
 */
static void mqtt_on_message(const char *topic, const uint8_t *payload,
                            uint32_t len, void *user)
{
    (void)user;
    ros_printf("mqtt: %s = %.*s\n", topic, (int)len, (const char *)payload);
}

/*
 * MQTT 演示：连接 → 订阅 → 发布 → 轮询收包 → 断开。
 * 参数：host/port - broker 地址；会话保存在静态 s_mqtt 中。
 * 返回：0 成功（订阅/发布失败不视为致命）；-1 连接失败。
 * 说明：连接后连续轮询 50×100ms，用于接收自己发布的消息。
 */
static int run_mqtt(const char *host, uint16_t port)
{
    mqtt_options_t opt;
    int i;
    int rc;

    ros_printf("--- MQTT %s:%u ---\n", host, (unsigned)port);
    memset(&opt, 0, sizeof(opt));
    opt.client_id = DEMO_MQTT_CLIENT_ID;
    opt.keepalive_s = 60U;
    opt.clean_session = true;

    (void)mqtt_client_init(&s_mqtt, mqtt_on_message, NULL);
    ros_puts("mqtt: connecting...");
    rc = mqtt_connect(&s_mqtt, host, port, &opt, 20000U);
    if (rc != NET_OK) {
        ros_printf("mqtt: connect failed (%d)\n", rc);
        return -1;
    }
    ros_puts("mqtt: connected");
    if (mqtt_subscribe(&s_mqtt, DEMO_MQTT_TOPIC, 0U) == NET_OK) {
        ros_puts("mqtt: subscribe ok");
    } else {
        ros_puts("mqtt: subscribe failed");
    }
    if (mqtt_publish(&s_mqtt, DEMO_MQTT_TOPIC, "hello", 5U, 0U, false) == NET_OK) {
        ros_puts("mqtt: publish ok");
    } else {
        ros_puts("mqtt: publish failed");
    }
    for (i = 0; i < 50; i++) {
        (void)mqtt_poll(&s_mqtt, 100U);
    }
    (void)mqtt_disconnect(&s_mqtt);
    ros_puts("mqtt: done");
    return 0;
}

/* ------------------------------------------------------------------ 命令 */

/* 命令 "ml307"：确保模组就绪后顺序执行全部演示项（sim/ping/http/net/mqtt）。 */
static int cmd_all(cmd_ctx_t *ctx, const char *args)
{
    (void)ctx;
    (void)args;
    if (ml307_ensure() != 0) {
        return -1;
    }
    (void)run_sim();
    (void)run_ping(DEMO_PING_HOST, 3U);
    (void)run_http(DEMO_HTTP_URL);
    (void)run_net(DEMO_TCP_HOST, (uint16_t)DEMO_TCP_PORT);
    (void)run_mqtt(DEMO_MQTT_HOST, (uint16_t)DEMO_MQTT_PORT);
    ros_puts("ml307: all tests done");
    return 0;
}

/* 命令 "sim"：确保模组就绪后打印 SIM 与信号信息。 */
static int cmd_sim(cmd_ctx_t *ctx, const char *args)
{
    (void)ctx;
    (void)args;
    if (ml307_ensure() != 0) {
        return -1;
    }
    return run_sim();
}

/* 命令 "http [url]"：确保模组就绪后执行 HTTP GET，缺省用内置示例 URL。 */
static int cmd_http(cmd_ctx_t *ctx, const char *args)
{
    char abuf[128];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *url = (argc >= 1) ? argv[0] : NULL;

    (void)ctx;
    if (ml307_ensure() != 0) {
        return -1;
    }
    return run_http((url != NULL && url[0] != '\0') ? url : DEMO_HTTP_URL);
}

/* 命令 "net [host] [port]"：确保模组就绪后执行 TCP 收发演示，缺省用内置主机/端口。 */
static int cmd_net(cmd_ctx_t *ctx, const char *args)
{
    char abuf[64];
    char *argv[3];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 3);
    const char *host = (argc >= 1) ? argv[0] : NULL;
    uint32_t port = 0U;

    (void)ctx;
    if (ml307_ensure() != 0) {
        return -1;
    }
    (void)cmd_arg_uint((argc >= 2) ? argv[1] : NULL, &port);
    if (host == NULL || host[0] == '\0') {
        host = DEMO_TCP_HOST;
    }
    if (port == 0U) {
        port = DEMO_TCP_PORT;
    }
    return run_net(host, (uint16_t)port);
}

/* 命令 "mqtt [host] [port]"：确保模组就绪后执行 MQTT 演示，缺省用内置 broker。 */
static int cmd_mqtt(cmd_ctx_t *ctx, const char *args)
{
    char abuf[64];
    char *argv[3];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 3);
    const char *host = (argc >= 1) ? argv[0] : NULL;
    uint32_t port = 0U;

    (void)ctx;
    if (ml307_ensure() != 0) {
        return -1;
    }
    (void)cmd_arg_uint((argc >= 2) ? argv[1] : NULL, &port);
    if (host == NULL || host[0] == '\0') {
        host = DEMO_MQTT_HOST;
    }
    if (port == 0U) {
        port = DEMO_MQTT_PORT;
    }
    return run_mqtt(host, (uint16_t)port);
}

/*
 * 命令 "ntp [server]"：网络校时，并把结果写入硬件 RTC。
 * 返回：0 成功；-1 模组未就绪、NTP 同步失败或 RTC 写入失败。
 * 说明：时间已在 ml307_get_ntp_time() 内换算为本地时区，RTC 直接保存 Unix 秒。
 */
static int cmd_ntp(cmd_ctx_t *ctx, const char *args)
{
    char abuf[64];
    char *argv[2];
    int argc = cmd_args_split(args, abuf, sizeof(abuf), argv, 2);
    const char *server = (argc >= 1) ? argv[0] : NULL;
    uint32_t ts = 0U;

    if (ml307_ensure() != 0) {
        return -1;
    }
    if (ml307_get_ntp_time(server, &ts) != 0) {
        cmd_printf(ctx, "ntp: sync failed\n");
        return -1;
    }
    if (ros_rtc_set_timestamp(ts) != ROS_OK) {
        cmd_printf(ctx, "ntp: rtc write failed\n");
        return -1;
    }
    cmd_printf(ctx, "ntp: unix=%u saved to rtc\n", (unsigned)ts);
    return 0;
}

static const cmd_t s_all_def = {
    "ml307", "run all ML307 tests (sim/ping/http/tcp/mqtt)",
    cmd_all, NULL, NULL, NULL, NULL
};

static const cmd_t s_sim_def = {
    "sim", "show ICCID/IMEI/IMSI/CSQ/reg/ip", cmd_sim, NULL, NULL, NULL, NULL
};

static const cmd_t s_http_def = {
    "http", "HTTP GET test [url]", cmd_http, NULL, NULL, NULL, NULL
};

static const cmd_t s_net_def = {
    "net", "TCP connect/send/recv test [host] [port]", cmd_net,
    NULL, NULL, NULL, NULL
};

static const cmd_t s_mqtt_def = {
    "mqtt", "MQTT connect/sub/pub test [host] [port]", cmd_mqtt,
    NULL, NULL, NULL, NULL
};

static const cmd_t s_ntp_def = {
    "ntp", "sync time via NTP and save to RTC [server]", cmd_ntp,
    NULL, NULL, NULL, NULL
};

/*
 * 注册全部 ML307 演示命令（ml307/sim/http/net/mqtt/ntp）。
 * 说明：默认不调用；命令名与其他模块冲突时由 cmd_register 按同名覆盖处理。
 */
void ml307_cmd_register(void)
{
    (void)cmd_register(&s_all_def);
    (void)cmd_register(&s_sim_def);
    (void)cmd_register(&s_http_def);
    (void)cmd_register(&s_net_def);
    (void)cmd_register(&s_mqtt_def);
    (void)cmd_register(&s_ntp_def);
}
