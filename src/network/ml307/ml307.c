#include "ml307.h"
#include "ros.h"
#include "common.h"
#include "libc/libc.h"
#include "at_urc.h"
#include "hal_def.h"
#include "datetime.h"
#include "net.h"

#include <stdlib.h>

#define ML307_RX_BUF_SIZE       128U    /* 单次从模组串口泵取的字节数 */
#define ML307_LINE_BUF_SIZE     768U    /* AT 行缓冲：需容纳 MQTT 下行 JSON */

static ml307_state_t s_state = ML307_STATE_OFF;
static bool s_connected = false;

static bool s_at_ready;
static hal_uart_t *s_uart;
static uint8_t s_rx_buf[ML307_RX_BUF_SIZE];
static char s_line_buf[ML307_LINE_BUF_SIZE];

/*
 * 从 AT 响应中提取第一段长度 >= min_digits 的连续数字（IMEI/ICCID/IMSI 共用）。
 * 参数：resp - 原始响应文本；out/size - 输出缓冲及容量；min_digits - 最少位数。
 * 返回：0 成功；-1 参数非法或没有足够长的数字段。
 * 说明：不足 min_digits 的数字段会被跳过并重新计数；输出按 size-1 截断，
 *       因此调用方缓冲至少要能容纳期望位数 + 1 个结尾 '\0'。
 */
static int extract_digits(const char *resp, char *out, uint32_t size, uint32_t min_digits)
{
    const char *p = resp;
    uint32_t i = 0;
    uint32_t run = 0;
    const char *run_start = NULL;

    if (resp == NULL || out == NULL || size == 0) {
        return -1;
    }
    while (*p != '\0') {
        if (*p >= '0' && *p <= '9') {
            if (run == 0) {
                run_start = p;
            }
            run++;
        } else {
            if (run >= min_digits) {
                break;
            }
            run = 0;
            run_start = NULL;
        }
        p++;
    }
    if (run_start == NULL || run < min_digits) {
        return -1;
    }
    for (i = 0; i < run && i < size - 1; i++) {
        out[i] = run_start[i];
    }
    out[i] = '\0';
    return 0;
}

/*
 * 初始化 ML307 驱动状态并初始化 AT 引擎。
 * 参数：config - AT 引擎配置（串口、收发缓冲、超时等），不可为 NULL。
 * 返回：0 成功；-1 参数非法或 AT 引擎初始化失败。
 * 说明：只做状态复位与引擎注册，不访问模组；真正的握手见 ml307_start()。
 */
int ml307_init(const at_config_t *config)
{
    if (config == NULL) {
        return -1;
    }
    s_state = ML307_STATE_OFF;
    s_connected = false;
    return at_init(config);
}

/*
 * 启动 AT 引擎并与模组握手：先 AT 连通性测试，再关闭回显（ATE0）。
 * 返回：0 成功，状态置 READY；-1 失败，状态置 ERROR。
 * 前提：已通过 ml307_init() 配置好串口。
 * 注意：发送 AT 前模组必须已上电启动；冷启动时调用方需要重试（见 ml307_ensure）。
 */
int ml307_start(void)
{
    ml307_state_t prev = s_state;
    (void)prev;

    if (at_start() != 0) {
        return -1;
    }
    s_state = ML307_STATE_STARTING;

    /* AT 连通性测试 + 关闭回显 */
    if (at_exec("AT", 1500) != AT_RESULT_OK) {
        s_state = ML307_STATE_ERROR;
        return -1;
    }
    at_exec("ATE0", 2000);

    s_state = ML307_STATE_READY;
    return 0;
}

/*
 * 停止 AT 引擎并清空连接标志。
 * 返回：恒为 0（不检查 at_stop 的结果）。
 * 说明：不发送去附着/掉电命令，模组仍保持当前联网状态。
 */
int ml307_stop(void)
{
    at_stop();
    s_state = ML307_STATE_OFF;
    s_connected = false;
    return 0;
}

/*
 * 软复位模组（AT+RESET）。
 * 返回：恒为 0；AT 失败被忽略。
 * 说明：命令发出后模组会断开并重启，状态置 OFF，需等其启动后重新 start。
 */
int ml307_reset(void)
{
    (void)at_exec("AT+RESET", 3000);
    s_state = ML307_STATE_OFF;
    s_connected = false;
    return 0;
}

/*
 * 驱动 AT 引擎（解析串口数据、分发 URC、判定命令超时）。
 * 返回：at_process() 的返回值（0 正常，<0 引擎错误）。
 * 说明：必须在主循环周期性调用；否则 URC（如 +MNTP）不会被处理，
 *       依赖等待 URC 的接口会一直超时。
 */
int ml307_process(void)
{
    return at_process();
}

/*
 * 绑定模组所用串口，供 ml307_ensure() 惰性初始化 AT 引擎。
 * 参数：uart - 已初始化的 UART 句柄（如 board_uart2()）。
 * 说明：仅保存指针，不访问硬件；需在首次网络操作前调用。
 */
void ml307_set_uart(hal_uart_t *uart)
{
    s_uart = uart;
}

/*
 * 首次使用时初始化 AT 引擎、模组握手与 net 后端（幂等）。
 * 返回：0 成功（含已初始化）；-1 未绑定串口、模组无响应或 net 初始化失败。
 * 前提：先调用 ml307_set_uart()；内部使用静态缓冲，非线程安全，应在单一
 *       任务中调用。
 * 流程：AT 握手（最多 20×500ms 等模组启动）→ CFUN/CPIN → 等待 CEREG 注册
 *       （最多 60s）→ 设置 APN 并激活 PDP → net_init。
 * 注意：未注册不直接返回错误，仍继续尝试激活 PDP 并初始化 net，便于上层在
 *       弱网下重试。
 */
int ml307_ensure(void)
{
    at_config_t cfg;

    if (s_at_ready) {
        return 0;
    }
    if (s_uart == NULL) {
        puts("ml307: uart not configured");
        return -1;
    }
    puts("ml307: init uart");
    memset(&cfg, 0, sizeof(cfg));
    cfg.uart = s_uart;
    cfg.rx_buffer = s_rx_buf;
    cfg.rx_buffer_size = (uint32_t)sizeof(s_rx_buf);
    cfg.line_buffer = s_line_buf;
    cfg.line_buffer_size = (uint32_t)sizeof(s_line_buf);
    cfg.default_timeout = 500U;
    cfg.default_retry = 0U;
    cfg.echo_enabled = 0U;
    if (ml307_init(&cfg) != 0) {
        puts("ml307: init failed");
        return -1;
    }
    /*
     * MCU 启动远快于模组：模组上电后需要数秒才能响应 AT。
     * 这里最多等待约 10s（20 次 × 500ms），避免开机后第一命令直接失败。
     */
    {
        int tries;

        for (tries = 0; tries < 20; tries++) {
            if (ml307_start() == 0) {
                break;
            }
            if (tries == 0) {
                puts("ml307: waiting for module boot...");
            }
            ros_sleep_ms(500U);
        }
        if (tries >= 20) {
            puts("ml307: no AT response");
            return -1;
        }
    }
    puts("ml307: ready");
    /*
     * 确保射频功能开启，并打印 SIM 状态，便于定位“无信号/未注册”。
     * CFUN=1 失败通常表示模组已在全功能模式，忽略即可。
     */
    (void)at_exec("AT+CFUN=1", 5000);
    (void)at_exec("AT+CPIN?", 3000);
    if (at_get_response() != NULL) {
        printf("ml307: cpin=%s\n", at_get_response());
    }

    /*
     * 等待蜂窝网络注册：模组刚上电时通常需要数秒到数十秒。
     * 未注册时 CGACT 必然失败，先等再激活 PDP。
     */
    {
        int registered = 0;
        int i;

        for (i = 0; i < 60; i++) {
            int16_t csq = 0;

            if (ml307_network_is_registered()) {
                registered = 1;
                break;
            }
            if ((i % 5) == 4) {
                (void)ml307_get_csq(&csq, NULL);
                printf("ml307: waiting registration (csq=%d)...\n",
                           (int)csq);
            }
            ros_sleep_ms(1000U);
        }
        (void)at_exec("AT+COPS?", 3000);
        if (at_get_response() != NULL) {
            printf("ml307: cops=%s\n", at_get_response());
        }
        if (!registered) {
            puts("ml307: network not registered (check SIM/antenna)");
        }
    }

    /* 激活 PDP；模组可能已激活而返回错误，忽略继续 */
    {
        int pdp = -1;
        char ip[48];
        int16_t csq = 0;
        int16_t ber = 0;

        (void)ml307_set_apn("CMNET", NULL, NULL);
        pdp = ml307_network_connect(NULL);
        (void)ml307_get_csq(&csq, &ber);
        if (ml307_get_ip(ip, sizeof(ip)) != 0) {
            ip[0] = '\0';
        }
        printf("ml307: pdp=%d reg=%d csq=%d ip=%s\n", pdp,
                   ml307_network_is_registered() ? 1 : 0, (int)csq,
                   (ip[0] != '\0') ? ip : "n/a");
    }
    if (net_init() != NET_OK) {
        puts("net: init failed");
        return -1;
    }
    s_at_ready = true;
    return 0;
}

/* 返回缓存的驱动状态机状态（不访问模组）。 */
ml307_state_t ml307_get_state(void)
{
    return s_state;
}

/*
 * 读取模组 IMEI（AT+CGSN=1）。
 * 参数：buffer/size - 输出缓冲及容量（建议 >= 16 字节）。
 * 返回：0 成功；-1 AT 失败或响应中未解析到 14/15 位数字。
 */
int ml307_get_imei(char *buffer, uint32_t size)
{
    const char *resp;

    if (at_exec("AT+CGSN=1", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    return extract_digits(resp, buffer, size, 14);
}

/*
 * 读取 SIM 卡 ICCID（AT+ICCID）。
 * 参数：buffer/size - 输出缓冲及容量（建议 >= 21 字节）。
 * 返回：0 成功；-1 AT 失败或未解析到 >= 10 位数字。
 * 说明：部分固件返回 "ICCID: <数字>"，数字提取会跳过前缀。
 */
int ml307_get_iccid(char *buffer, uint32_t size)
{
    const char *resp;

    if (at_exec("AT+ICCID", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    return extract_digits(resp, buffer, size, 10);
}

/* 读取 IMSI（AT+CIMI）；返回 0 成功，-1 AT 失败或解析失败。 */
int ml307_get_imsi(char *buffer, uint32_t size)
{
    const char *resp;

    if (at_exec("AT+CIMI", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    return extract_digits(resp, buffer, size, 10);
}

/*
 * 解析 "+CSQ: <rssi>[,<ber>]"。
 * 参数：resp - 响应文本；rssi - 输出信号值（0..31，99 表示未知）；
 *       ber - 输出误码率，可为 NULL。
 * 返回解析到的字段数（0 表示无有效数据）；不引入 libc scanf，省 Flash。
 * 说明：ber 初始为 -1，仅在第二个字段存在且为数字时才被赋值。
 */
static int ml307_parse_csq(const char *resp, int *rssi, int *ber)
{
    const char *p;
    int n;

    if (resp == NULL || rssi == NULL) {
        return 0;
    }
    p = strstr(resp, "+CSQ:");
    if (p == NULL) {
        return 0;
    }
    p += 5;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p < '0' || *p > '9') {
        return 0;
    }
    *rssi = 0;
    while (*p >= '0' && *p <= '9') {
        *rssi = *rssi * 10 + (*p - '0');
        p++;
    }
    n = 1;

    if (ber != NULL) {
        *ber = -1;
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (*p == ',') {
            p++;
            while (*p == ' ' || *p == '\t') {
                p++;
            }
            if (*p >= '0' && *p <= '9') {
                *ber = 0;
                while (*p >= '0' && *p <= '9') {
                    *ber = *ber * 10 + (*p - '0');
                    p++;
                }
                n = 2;
            }
        }
    }
    return n;
}

/*
 * 读取信号强度并换算成 dBm 写入 info->rssi。
 * 参数：info - 输出结构，不可为 NULL（本函数只写 rssi 字段）。
 * 返回：0 成功；-1 参数非法或 AT 失败/解析失败。
 * 注意：这里不排除 CSQ=99（未知），会算出 85dBm 的无效值；
 *       需要区分未知状态时请改用 ml307_get_csq()。
 */
int ml307_get_signal(ml307_info_t *info)
{
    const char *resp;
    int rssi = 0;

    if (info == NULL) {
        return -1;
    }
    if (at_exec("AT+CSQ", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    if (ml307_parse_csq(resp, &rssi, NULL) >= 1) {
        /* 0..31 映射到 dBm（约 -113 + rssi*2） */
        info->rssi = (int16_t)(-113 + rssi * 2);
        return 0;
    }
    return -1;
}

/*
 * 读取 CSQ 原始值与误码率。
 * 参数：csq - 必填输出，0..31 或 99（未知）；ber - 可选，0..99，-1 表示未知。
 * 返回：0 成功；-1 参数非法、AT 失败或 CSQ 超出合法范围。
 * 说明：CSQ 是 dBm 档位，换算公式见 ml307_get_signal()。
 */
int ml307_get_csq(int16_t *csq, int16_t *ber)
{
    const char *resp;
    int c = -1;
    int b = -1;

    if (csq == NULL) {
        return -1;
    }
    if (at_exec("AT+CSQ", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    if (ml307_parse_csq(resp, &c, &b) < 1) {
        return -1;
    }
    if (c < 0 || (c > 31 && c != 99)) {
        return -1;      /* 非法 CSQ（保留 99 表示未知） */
    }
    *csq = (int16_t)c;
    if (ber != NULL) {
        *ber = (int16_t)b;
    }
    return 0;
}

/*
 * 校验字符串能否安全嵌入 AT 命令的引号参数中。
 * 参数：s - 待校验字符串（NULL 视为合法）；max_len - 允许的最大长度。
 * 返回：true 合法；false 过长或含 " \ CR LF（防止注入/破坏命令格式）。
 */
static bool at_quoted_param_valid(const char *s, size_t max_len)
{
    size_t len;

    if (s == NULL) {
        return true;
    }
    len = strlen(s);
    if (len >= max_len) {
        return false;
    }
    return strchr(s, '"') == NULL && strchr(s, '\\') == NULL &&
           strchr(s, '\r') == NULL && strchr(s, '\n') == NULL;
}

/*
 * 设置 PDP 上下文 1 的 APN 及可选鉴权（AT+CGDCONT / AT+CGAUTH）。
 * 参数：apn - 必填且非空；username/password - 可为 NULL/空，两者都空则不配鉴权。
 * 返回：0 成功；-1 参数非法（含非法字符或超长）或 AT 执行失败。
 * 说明：上下文编号固定为 1，必须与 ml307_network_connect() 激活的上下文一致。
 */
int ml307_set_apn(const char *apn, const char *username, const char *password)
{
    char cmd[192];

    if (apn == NULL || apn[0] == '\0' || !at_quoted_param_valid(apn, 64U) ||
        !at_quoted_param_valid(username, 64U) ||
        !at_quoted_param_valid(password, 64U)) {
        return -1;
    }

    snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
    if (at_exec(cmd, 5000) != AT_RESULT_OK) {
        return -1;
    }

    if ((username != NULL && username[0] != '\0') ||
        (password != NULL && password[0] != '\0')) {
        snprintf(cmd, sizeof(cmd), "AT+CGAUTH=1,1,\"%s\",\"%s\"",
                 (username != NULL) ? username : "",
                 (password != NULL) ? password : "");
        if (at_exec(cmd, 5000) != AT_RESULT_OK) {
            return -1;
        }
    }
    return 0;
}

/* ---------------------------- 网络时间（AT+MNTP） ---------------------------- */

/*
 * NTP 同步参数：URC 前缀、默认服务器、端口、模组侧超时、本地等待上限，
 * 以及时间串缓冲长度（"yy/MM/dd,hh:mm:ss±zz" 共 19 字符，留足余量）。
 */
#define ML307_NTP_URC           "+MNTP:"
#define ML307_NTP_DEFAULT_SRV   "ntp1.aliyun.com"
#define ML307_NTP_PORT          123U
#define ML307_NTP_TIMEOUT_S     30U
#define ML307_NTP_WAIT_MS       35000U
#define ML307_NTP_TIME_MAX      32U

static bool s_ntp_urc;
static volatile bool s_ntp_done;
static volatile int s_ntp_result;
static char s_ntp_time[ML307_NTP_TIME_MAX];

/*
 * 从 *pp 处读取两位十进制数字并前移指针。
 * 返回：0..99；-1 表示不是两位数字（此时指针不动）。
 */
static int ml307_digit2(const char **pp)
{
    const char *p = *pp;

    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') {
        return -1;
    }
    *pp = p + 2;
    return (p[0] - '0') * 10 + (p[1] - '0');
}

/*
 * 断言 *pp 处为字符 c 并前移一位。
 * 返回：0 匹配；-1 不匹配（指针不动）。
 */
static int ml307_expect(const char **pp, char c)
{
    if (**pp != c) {
        return -1;
    }
    (*pp)++;
    return 0;
}

/*
 * 解析模组时间串 "yy/MM/dd,hh:mm:ss±zz"（zz 为时区的 4 倍）。
 * 实测 ML307R 返回的日期时间是 UTC，±zz 表示所在时区（+32 = UTC+8），
 * 因此加上时区偏移得到本地墙钟时间，再写入 RTC。
 * 参数：s - 模组时间串（19 字符）；time - 输出 Unix 秒（已加时区偏移）。
 * 返回：0 成功；-1 格式错误、日期非法或结果超出 32 位范围。
 */
static int ml307_ntp_to_local(const char *s, uint32_t *time)
{
    const char *p = s;
    datetime_t dt;
    int64_t ts;
    int v;
    int tz;
    int sign = 1;

    memset(&dt, 0, sizeof(dt));

    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.year = (uint16_t)(2000 + v);
    if (ml307_expect(&p, '/') != 0) return -1;
    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.month = (uint8_t)v;
    if (ml307_expect(&p, '/') != 0) return -1;
    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.day = (uint8_t)v;
    if (ml307_expect(&p, ',') != 0) return -1;
    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.hour = (uint8_t)v;
    if (ml307_expect(&p, ':') != 0) return -1;
    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.minute = (uint8_t)v;
    if (ml307_expect(&p, ':') != 0) return -1;
    if ((v = ml307_digit2(&p)) < 0) return -1;
    dt.second = (uint8_t)v;

    if (*p == '+') {
        p++;
    } else if (*p == '-') {
        sign = -1;
        p++;
    } else {
        return -1;
    }
    if ((v = ml307_digit2(&p)) < 0) return -1;
    tz = sign * v;                          /* 例如 +32 = UTC+8 */

    if (!datetime_is_valid(&dt) ||
        datetime_to_timestamp(&dt, &ts) != 0) {
        return -1;
    }
    ts += (int64_t)tz * 900;                /* UTC -> 本地时间 */
    if (ts < 0 || ts > (int64_t)0xFFFFFFFF) {
        return -1;
    }
    *time = (uint32_t)ts;
    return 0;
}

/*
 * +MNTP URC 回调：解析结果码与可选时间串，写入静态结果供查询函数读取。
 * 格式：+MNTP: <result>[,"yy/MM/dd,hh:mm:ss±zz"]。
 * 说明：运行在 at_process() 上下文（非中断），不可阻塞；时间串超长截断。
 */
static void ml307_ntp_urc(const char *line, uint32_t len, void *user)
{
    const char *p;
    const char *end = line + len;
    int result = 0;
    uint32_t n = 0U;

    (void)user;
    if (line == NULL || len < 8U || !libc_starts_with(line, ML307_NTP_URC)) {
        return;
    }
    p = line + 7;
    while (p < end && *p >= '0' && *p <= '9') {
        result = result * 10 + (*p - '0');
        p++;
    }
    while (p < end && (*p == ' ' || *p == '\t' || *p == ',')) {
        p++;
    }
    if (p < end && *p == '"') {
        p++;
        while (p < end && *p != '"' && n + 1U < ML307_NTP_TIME_MAX) {
            s_ntp_time[n++] = *p++;
        }
    }
    s_ntp_time[n] = '\0';
    s_ntp_result = result;
    s_ntp_done = true;
}

/*
 * 通过 AT+MNTP 同步网络时间并转换为本地 Unix 秒。
 * 参数：server - NTP 服务器，NULL/空串用默认 ntp1.aliyun.com；
 *       time - 输出 Unix 秒（已含时区偏移，可直接写 RTC）。
 * 返回：0 成功；-1 参数非法、命令失败、等待超时或解析失败。
 * 前提：PDP 已激活，否则模组无法访问 NTP。
 * 时序：执行命令后轮询 at_process 最长 35s（模组侧超时 30s），期间阻塞当前任务。
 * 注意：URC 只注册一次并常驻全局表；s_ntp_done 为 volatile，供轮询使用。
 */
int ml307_get_ntp_time(const char *server, uint32_t *time)
{
    char cmd[128];
    uint32_t start;
    int n;

    if (time == NULL) {
        return -1;
    }
    if (server == NULL || server[0] == '\0') {
        server = ML307_NTP_DEFAULT_SRV;
    }
    if (!at_quoted_param_valid(server, 96U)) {
        return -1;
    }

    if (!s_ntp_urc) {
        if (at_urc_register(ML307_NTP_URC, ml307_ntp_urc, NULL) != 0) {
            return -1;
        }
        s_ntp_urc = true;
    }

    s_ntp_done = false;
    s_ntp_result = -1;
    s_ntp_time[0] = '\0';

    n = snprintf(cmd, sizeof(cmd), "AT+MNTP=\"%s\",%u,0,%u", server,
                   (unsigned)ML307_NTP_PORT, (unsigned)ML307_NTP_TIMEOUT_S);
    if (n <= 0 || n >= (int)sizeof(cmd)) {
        return -1;
    }
    if (at_exec(cmd, 5000U) != AT_RESULT_OK) {
        return -1;
    }

    start = hal_tick_get();
    while (!s_ntp_done &&
           (uint32_t)(hal_tick_get() - start) < ML307_NTP_WAIT_MS) {
        (void)at_process();
        ros_sleep_ms(10U);
    }
    if (!s_ntp_done || s_ntp_result != 0 || s_ntp_time[0] == '\0') {
        return -1;
    }
    return ml307_ntp_to_local(s_ntp_time, time);
}

/*
 * 读取一个逗号分隔字段（可带成对双引号），并前移到下一字段起点。
 * 参数：p - 当前位置；out/cap - 输出缓冲及容量（超长截断）。
 * 返回：指向下一字段（逗号之后）的指针。
 */
static const char *wifi_next_field(const char *p, char *out, size_t cap)
{
    size_t n = 0U;
    bool quoted = false;

    p = libc_skip_ws(p);
    if (*p == '"') {
        quoted = true;
        p++;
    }
    while (*p != '\0') {
        if (quoted) {
            if (*p == '"') {
                p++;
                break;
            }
        } else if (*p == ',') {
            break;
        }
        if (n + 1U < cap) {
            out[n++] = *p;
        }
        p++;
    }
    out[n] = '\0';
    if (*p == ',') {
        p++;
    }
    return p;
}

/*
 * 解析一行 WiFi 扫描结果：+WIFISCAN: "ssid",bssid,rssi,channel。
 * 参数：line - 单行文本；ap - 输出热点信息。
 * 返回：0 成功；-1 非扫描行或字段缺失/越界。
 * 说明：ssid/bssid 为空即判失败；rssi 限定 -120..0 dBm，channel 0..255。
 */
static int parse_wifi_line(const char *line, ml307_wifi_ap_t *ap)
{
    const char *p;
    char num[8];
    char *end = NULL;
    long value;

    p = strstr(line, "+WIFISCAN:");
    if (p == NULL) {
        p = strstr(line, "+WIFI:");
    }
    if (p == NULL) {
        return -1;
    }
    p = strchr(p, ':');
    if (p == NULL) {
        return -1;
    }
    p++;

    p = wifi_next_field(p, ap->ssid, sizeof(ap->ssid));
    if (ap->ssid[0] == '\0') {
        return -1;
    }
    p = wifi_next_field(p, ap->bssid, sizeof(ap->bssid));
    if (ap->bssid[0] == '\0') {
        return -1;
    }
    p = wifi_next_field(p, num, sizeof(num));
    (void)libc_trim(num);
    value = strtol(num, &end, 10);
    if (end == num || *end != '\0' || value < -120 || value > 0) {
        return -1;
    }
    ap->rssi = (int16_t)value;

    p = wifi_next_field(p, num, sizeof(num));
    (void)libc_trim(num);
    value = strtol(num, &end, 10);
    if (end == num || *end != '\0' || value < 0 || value > 255) {
        return -1;
    }
    ap->channel = (uint8_t)value;
    return 0;
}

/*
 * 扫描周边 WiFi 热点（AT+WIFISCAN）。
 * 参数：aps - 输出数组；max_count - 数组容量；count - 返回实际条数（必填）。
 * 返回：0 成功（含无结果）；-1 参数非法或 AT 失败（扫描超时 15s）。
 * 说明：响应为多行，按 '\n' 切行后逐行解析，单行超过 191 字节会被截断；
 *       模组固件不支持该命令时返回 -1。
 */
int ml307_get_wifi_list(ml307_wifi_ap_t *aps, uint8_t max_count, uint8_t *count)
{
    const char *resp;
    const char *p;
    char line[192];
    uint8_t n = 0U;

    if (count == NULL || (aps == NULL && max_count > 0U)) {
        return -1;
    }
    *count = 0U;
    if (max_count == 0U) {
        return 0;
    }
    if (at_exec("AT+WIFISCAN", 15000) != AT_RESULT_OK) {
        return -1;
    }

    resp = at_get_response();
    if (resp == NULL) {
        return 0;
    }

    p = resp;
    while (*p != '\0' && n < max_count) {
        const char *eol = strchr(p, '\n');
        size_t len = (eol != NULL) ? (size_t)(eol - p) : strlen(p);
        char *cr;

        if (len >= sizeof(line)) {
            len = sizeof(line) - 1U;
        }
        memcpy(line, p, len);
        line[len] = '\0';
        cr = strchr(line, '\r');
        if (cr != NULL) {
            *cr = '\0';
        }
        if (parse_wifi_line(line, &aps[n]) == 0) {
            n++;
        }
        if (eol == NULL) {
            break;
        }
        p = eol + 1;
    }

    *count = n;
    return 0;
}

/*
 * 激活 PDP 上下文 1，可选同时设置 APN。
 * 参数：config - 可为 NULL；非空且 apn 非空则追加 AT+CGDCONT。
 * 返回：0 成功；-1 AT 执行失败。
 * 注意：先 AT+CGACT=1,1 再 CGDCONT，若本次才首次设置新 APN，激活可能仍用
 *       旧/默认 APN；换 APN 重连时请先 ml307_set_apn() 再调用本函数。
 *       成功后按 CEREG 结果把状态置 CONNECTED 或 REGISTERING（多一次 AT 查询）。
 */
int ml307_network_connect(const pdp_config_t *config)
{
    char cmd[96];

    if (at_exec("AT+CGACT=1,1", 5000) != AT_RESULT_OK) {
        return -1;
    }
    if (config != NULL && config->apn[0] != '\0') {
        snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", config->apn);
        if (at_exec(cmd, 5000) != AT_RESULT_OK) {
            return -1;
        }
    }

    s_connected = true;
    if (ml307_network_is_registered()) {
        s_state = ML307_STATE_CONNECTED;
    } else {
        s_state = ML307_STATE_REGISTERING;
    }
    return 0;
}

/*
 * 去激活 PDP 上下文 1（AT+CGACT=0,1）。
 * 返回：恒为 0（AT 失败被忽略），状态置 READY 并清连接标志。
 */
int ml307_network_disconnect(void)
{
    (void)at_exec("AT+CGACT=0,1", 3000);
    s_connected = false;
    s_state = ML307_STATE_READY;
    return 0;
}

/*
 * 查询蜂窝网络注册状态（AT+CEREG?）。
 * 返回：true 已注册（stat=1 本地或 5 漫游）；false 未注册/查询失败。
 * 注意：每次调用都会产生一次阻塞 AT 事务（3s 超时），不要在紧循环中频繁调用。
 */
bool ml307_network_is_registered(void)
{
    const char *resp;

    if (at_exec("AT+CEREG?", 3000) != AT_RESULT_OK) {
        return false;
    }
    resp = at_get_response();
    if (resp == NULL) {
        return false;
    }
    /* 已注册：+CEREG: <n>,1 或 <n>,5 */
    return (strstr(resp, ",1") != NULL) ||
           (strstr(resp, ",5") != NULL);
}

/* 返回缓存的 PDP 连接标志（不访问模组）。 */
bool ml307_network_is_connected(void)
{
    return s_connected;
}

/*
 * 读取 PDP 上下文 1 分配的 IP（AT+CGPADDR=1）。
 * 参数：buffer/size - 输出缓冲及容量。
 * 返回：0 成功；-1 参数非法、AT 失败或响应中无带引号的地址。
 * 说明：地址超过 size-1 时截断；PDP 未激活时通常返回 -1。
 */
int ml307_get_ip(char *buffer, uint32_t size)
{
    const char *resp;
    const char *p;

    if (buffer == NULL || size == 0) {
        return -1;
    }
    if (at_exec("AT+CGPADDR=1", 3000) != AT_RESULT_OK) {
        return -1;
    }
    resp = at_get_response();
    p = (resp != NULL) ? strstr(resp, "\"") : NULL;
    if (p != NULL) {
        const char *q = strstr(p + 1, "\"");
        uint32_t len;
        if (q == NULL) {
            return -1;
        }
        len = (uint32_t)(q - p - 1);
        if (len >= size) {
            len = size - 1;
        }
        memcpy(buffer, p + 1, len);
        buffer[len] = '\0';
        return 0;
    }
    return -1;
}