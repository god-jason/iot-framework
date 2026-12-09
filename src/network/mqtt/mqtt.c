/*
 * mqtt.c - MQTT 3.1.1 最小客户端
 *
 * 收发都基于 net_stream_t（src/utils/stream/net_stream.h）；入站 PUBLISH 通过回调上抛，
 * QoS1 会自动回 PUBACK；QoS1 发布等待 PUBACK。
 */

#include "mqtt.h"


#include <stdio.h>
#include <string.h>

#define MQTT_CONNECT        0x10U
#define MQTT_CONNACK        0x20U
#define MQTT_PUBLISH        0x30U
#define MQTT_PUBACK         0x40U
#define MQTT_SUBSCRIBE      0x82U
#define MQTT_SUBACK         0x90U
#define MQTT_PINGREQ        0xC0U
#define MQTT_PINGRESP       0xD0U
#define MQTT_DISCONNECT     0xE0U

/* 追加 UTF-8 字符串（2 字节长度前缀），越界返回 false */
static bool mqtt_put_str(uint8_t *buf, uint32_t cap, uint32_t *off,
                         const char *s)
{
    size_t len = strlen(s);

    if (len > 0xFFFFU || *off + 2U + len > cap) {
        return false;
    }
    buf[(*off)++] = (uint8_t)(len >> 8);
    buf[(*off)++] = (uint8_t)(len & 0xFFU);
    memcpy(&buf[*off], s, len);
    *off += (uint32_t)len;
    return true;
}

/*
 * 从流中读满 len 字节。
 * 返回 NET_OK；尚未收到任何字节时返回 NET_ERR_TIMEOUT（调用方可重试）；
 * 读失败或已收到部分数据后超时返回 NET_ERR_CLOSED。
 * 已消费的字节无法回滚，半包超时只能置 connected=false 让上层重连，
 * 否则残留字节会被当成后续报文的头部，造成持续错位。
 */
static int mqtt_read_full(mqtt_client_t *c, uint8_t *buf, uint32_t len,
                          uint32_t timeout_ms)
{
    uint32_t got = 0U;

    while (got < len) {
        int n = stream_read(&c->stream.base, &buf[got], len - got, timeout_ms);

        if (n > 0) {
            got += (uint32_t)n;
            continue;
        }
        if (n < 0) {
            c->connected = false;
            return NET_ERR_CLOSED;
        }
        if (got == 0U) {
            return NET_ERR_TIMEOUT;     /* 尚未开始收包：正常无数据 */
        }
        /* 半包超时：已消费的报头/部分负载无法回滚，断开重连避免流失步 */
        c->connected = false;
        return NET_ERR_CLOSED;
    }
    return NET_OK;
}

/* 发送一个完整报文：type + 变长 remaining + body
 * remaining length 按 7 位一组编码，每字节 bit7 表示后面还有续字节；
 * 头部与 body 分两次写，调用方需保证 stream 已绑定。 */
static int mqtt_send(mqtt_client_t *c, uint8_t type, const uint8_t *body,
                     uint32_t len)
{
    uint8_t hdr[5];
    uint32_t n = 1U;
    uint32_t v = len;
    int rc;

    hdr[0] = type;
    do {
        uint8_t d = (uint8_t)(v % 128U);

        v /= 128U;
        if (v != 0U) {
            d |= 0x80U;
        }
        hdr[n++] = d;
    } while (v != 0U);

    rc = stream_write(&c->stream.base, hdr, n);
    if (rc < 0) {
        return rc;
    }
    if (len != 0U) {
        rc = stream_write(&c->stream.base, body, len);
        if (rc < 0) {
            return rc;
        }
    }
    return NET_OK;
}

/*
 * 读出一个完整报文：固定头首字节 + 变长 remaining length + 报文体。
 * remaining 最多 4 字节编码（7 位一组），超过 4 字节视为非法流。
 * remaining 超过 cap 时先把整段字节丢弃再返回 NET_ERR_NOMEM，
 * 保证字节流仍对齐到下一报文边界；cap 为 0 则直接断开（无法丢弃）。
 * 返回 NET_OK / NET_ERR_NOMEM（已丢弃）/ NET_ERR_IO / 底层读错误。
 */
static int mqtt_rx(mqtt_client_t *c, uint8_t *type, uint8_t *body,
                   uint32_t cap, uint32_t *body_len, uint32_t timeout_ms)
{
    uint32_t remaining = 0U;
    uint32_t mult = 1U;
    int i;
    int rc;
    uint8_t b;

    rc = mqtt_read_full(c, &b, 1U, timeout_ms);
    if (rc != NET_OK) {
        return rc;
    }
    *type = b;

    for (i = 0; i < 4; i++) {
        rc = mqtt_read_full(c, &b, 1U, timeout_ms);
        if (rc != NET_OK) {
            return rc;
        }
        remaining += (uint32_t)(b & 0x7FU) * mult;
        mult *= 128U;
        if ((b & 0x80U) == 0U) {
            break;
        }
    }
    if (i == 4) {
        return NET_ERR_IO;
    }
    if (remaining > cap) {
        /* 报文超过缓冲：先丢弃 remaining 字节保持流对齐，再报错，
         * 否则残留字节会被当作下一个报文的头，导致后续全部错位。 */
        uint32_t left = remaining;

        if (cap == 0U) {
            c->connected = false;
            return NET_ERR_NOMEM;
        }
        while (left > 0U) {
            uint32_t chunk = (left < cap) ? left : cap;

            rc = mqtt_read_full(c, body, chunk, timeout_ms);
            if (rc != NET_OK) {
                return rc;
            }
            left -= chunk;
        }
        return NET_ERR_NOMEM;
    }
    if (remaining != 0U) {
        rc = mqtt_read_full(c, body, remaining, timeout_ms);
        if (rc != NET_OK) {
            return rc;
        }
    }
    *body_len = remaining;
    return NET_OK;
}

/* 处理入站 PUBLISH / PINGRESP；其他类型忽略 */
static int mqtt_dispatch(mqtt_client_t *c, uint8_t type, const uint8_t *body,
                         uint32_t len)
{
    uint8_t kind = (uint8_t)(type & 0xF0U);

    if (kind == MQTT_PUBLISH) {
        uint16_t tlen;
        uint32_t off;
        uint32_t n;
        uint8_t qos = (uint8_t)((type >> 1) & 0x03U);
        char topic[MQTT_TOPIC_MAX];

        if (len < 2U) {
            return NET_ERR_IO;
        }
        tlen = (uint16_t)(((uint16_t)body[0] << 8) | body[1]);
        if (tlen == 0U || 2U + (uint32_t)tlen > len) {
            return NET_ERR_IO;
        }
        n = (tlen < (uint16_t)(MQTT_TOPIC_MAX - 1U)) ? tlen
                                                     : (uint16_t)(MQTT_TOPIC_MAX - 1U);
        memcpy(topic, &body[2], n);
        topic[n] = '\0';
        off = 2U + tlen;

        if (qos == 2U) {
            /* 不支持 QoS2（订阅侧已限制为 ≤1）：直接丢弃，不做 PUBREC 握手 */
            return NET_OK;
        }
        if (qos == 1U) {
            uint8_t ack[2];

            if (off + 2U > len) {
                return NET_ERR_IO;
            }
            ack[0] = body[off];
            ack[1] = body[off + 1U];
            off += 2U;
            if (c->cb != NULL) {
                c->cb(topic, &body[off], len - off, c->user);
            }
            return mqtt_send(c, MQTT_PUBACK, ack, 2U);
        }
        if (c->cb != NULL) {
            c->cb(topic, &body[off], len - off, c->user);
        }
        return NET_OK;
    }
    return NET_OK;
}

/* 等待指定类型报文（期间处理 PUBLISH 等） */
static int mqtt_wait(mqtt_client_t *c, uint8_t expect, uint8_t *body,
                     uint32_t cap, uint32_t *body_len, uint32_t timeout_ms)
{
    for (;;) {
        uint8_t type;
        uint32_t len = 0U;
        int rc = mqtt_rx(c, &type, body, cap, &len, timeout_ms);

        if (rc == NET_ERR_NOMEM) {
            continue;               /* 超大入站报文已丢弃，继续等待目标报文 */
        }
        if (rc != NET_OK) {
            return rc;
        }
        if (type == expect) {
            if (body_len != NULL) {
                *body_len = len;
            }
            return NET_OK;
        }
        rc = mqtt_dispatch(c, type, body, len);
        if (rc != NET_OK) {
            return rc;
        }
    }
}

/*
 * 初始化客户端：清零状态、记录回调与上下文、packet id 从 1 开始。
 * 不建立连接、不占用网络资源；cb/user 只保存指针，生命周期由调用方保证。
 * 返回 NET_OK；c 为 NULL 返回 NET_ERR_PARAM。
 */
int mqtt_client_init(mqtt_client_t *c, mqtt_message_cb cb, void *user)
{
    if (c == NULL) {
        return NET_ERR_PARAM;
    }
    memset(c, 0, sizeof(*c));
    c->cb = cb;
    c->user = user;
    c->next_pid = 1U;
    return NET_OK;
}

/*
 * 建立 TCP 连接并完成 CONNECT/CONNACK 握手。
 *
 * CONNECT 可变头格式（多字节整数均为大端）：
 *   [0x00 0x04 "MQTT"][协议级别 0x04][连接标志][keepalive BE16]
 *   [client_id: BE16 长度前缀][username?][password?]
 * 连接标志位：bit1=clean_session，bit7=username 存在，bit6=password 存在；
 * 用户名/密码为空串时不下发对应字段，但仍保持标志位与字段一致。
 *
 * opt 中的字符串只在本次调用期间读取，不保存指针（避免悬空）。
 * 任一步失败都会关闭已建立的流，不泄漏 socket；
 * CONNACK 返回码非 0 时按 NET_ERR_IO 处理。
 */
int mqtt_connect(mqtt_client_t *c, const char *host, uint16_t port,
                 const mqtt_options_t *opt, uint32_t timeout_ms)
{
    uint8_t body[MQTT_BUF_MAX];
    uint32_t n = 0U;
    uint8_t flags = 0U;
    uint16_t keepalive;
    uint8_t ack[4];
    uint32_t ack_len = 0U;
    int rc;

    if (c == NULL || host == NULL || opt == NULL ||
        opt->client_id == NULL || opt->client_id[0] == '\0') {
        return NET_ERR_PARAM;
    }

    rc = net_open(&c->sock, NET_TCP, host, port, timeout_ms);
    if (rc != NET_OK) {
        return rc;
    }
    rc = net_stream_attach(&c->stream, &c->sock);
    if (rc != 0) {
        (void)net_close(&c->sock);
        return rc;
    }

    keepalive = (opt->keepalive_s != 0U) ? opt->keepalive_s : 60U;
    if (opt->clean_session) {
        flags |= 0x02U;
    }
    if (opt->username != NULL && opt->username[0] != '\0') {
        flags |= 0x80U;
    }
    if (opt->password != NULL && opt->password[0] != '\0') {
        flags |= 0x40U;
    }

    if (!mqtt_put_str(body, sizeof(body), &n, "MQTT") ||
        n + 4U > sizeof(body)) {
        net_stream_close(&c->stream);
        return NET_ERR_PARAM;
    }
    body[n++] = 4U;                 /* protocol level */
    body[n++] = flags;
    body[n++] = (uint8_t)(keepalive >> 8);
    body[n++] = (uint8_t)(keepalive & 0xFFU);
    if (!mqtt_put_str(body, sizeof(body), &n, opt->client_id)) {
        net_stream_close(&c->stream);
        return NET_ERR_PARAM;
    }
    if ((flags & 0x80U) != 0U &&
        !mqtt_put_str(body, sizeof(body), &n, opt->username)) {
        net_stream_close(&c->stream);
        return NET_ERR_PARAM;
    }
    if ((flags & 0x40U) != 0U &&
        !mqtt_put_str(body, sizeof(body), &n, opt->password)) {
        net_stream_close(&c->stream);
        return NET_ERR_PARAM;
    }

    rc = mqtt_send(c, MQTT_CONNECT, body, n);
    if (rc < 0) {
        net_stream_close(&c->stream);
        return rc;
    }
    rc = mqtt_wait(c, MQTT_CONNACK, ack, sizeof(ack), &ack_len, timeout_ms);
    if (rc != NET_OK) {
        net_stream_close(&c->stream);
        return rc;
    }
    if (ack_len < 2U || ack[1] != 0U) {
        net_stream_close(&c->stream);
        return NET_ERR_IO;
    }
    c->connected = true;
    c->next_pid = 1U;
    return NET_OK;
}

/*
 * 发布一条 PUBLISH 报文。
 * 可变头：topic（BE16 长度前缀）+ [qos1 时 pid BE16] + payload；
 * 固定头首字节 = 0x30 | (qos << 1) | retain。
 * 负载整段拷贝进 MQTT_BUF_MAX 字节的栈缓冲，不保留 payload 指针。
 * qos=1 时阻塞等待 PUBACK（固定 5s）并校验 packet id，避免把历史/
 * 迟到的应答误判为本次发布成功；qos 仅支持 0/1。
 * 返回 NET_OK / NET_ERR_PARAM（参数或缓冲越界）/ 底层网络错误。
 */
int mqtt_publish(mqtt_client_t *c, const char *topic, const void *payload,
                 uint32_t len, uint8_t qos, bool retain)
{
    uint8_t body[MQTT_BUF_MAX];
    uint32_t n = 0U;
    uint8_t type;
    uint16_t pid = 0U;
    int rc;

    if (c == NULL || !c->connected || topic == NULL ||
        (payload == NULL && len != 0U) || qos > 1U) {
        return NET_ERR_PARAM;
    }
    if (!mqtt_put_str(body, sizeof(body), &n, topic)) {
        return NET_ERR_PARAM;
    }
    if (qos == 1U) {
        pid = c->next_pid++;
        if (pid == 0U) {
            pid = c->next_pid++;
        }
        if (n + 2U > sizeof(body)) {
            return NET_ERR_PARAM;
        }
        body[n++] = (uint8_t)(pid >> 8);
        body[n++] = (uint8_t)(pid & 0xFFU);
    }
    if (n + len > sizeof(body)) {
        return NET_ERR_PARAM;
    }
    if (len != 0U) {
        memcpy(&body[n], payload, len);
        n += len;
    }

    type = (uint8_t)(MQTT_PUBLISH | ((qos & 1U) << 1) |
                     (retain ? 0x01U : 0x00U));
    rc = mqtt_send(c, type, body, n);
    if (rc < 0) {
        return rc;
    }
    if (qos == 1U) {
        uint8_t ack[4];
        uint32_t ack_len = 0U;

        rc = mqtt_wait(c, MQTT_PUBACK, ack, sizeof(ack), &ack_len, 5000U);
        if (rc != NET_OK) {
            return rc;
        }
        /* 校验 PUBACK 的 packet id 与本次发布一致，避免误认历史应答 */
        if (ack_len < 2U ||
            (uint16_t)(((uint16_t)ack[0] << 8) | ack[1]) != pid) {
            return NET_ERR_IO;
        }
    }
    return NET_OK;
}

/*
 * 订阅单个主题（固定头 0x82，即 qos1 的 SUBSCRIBE 报文）。
 * 可变头：packet id BE16 + topic（BE16 长度前缀）+ 期望 qos（1 字节）。
 * 阻塞等待 SUBACK（5s）：返回码 0x80 表示订阅被拒，同时校验 packet id
 * 与本请求一致；返回 NET_OK 表示服务端已接受该订阅。
 */
int mqtt_subscribe(mqtt_client_t *c, const char *topic, uint8_t qos)
{
    uint8_t body[MQTT_BUF_MAX];
    uint8_t ack[8];
    uint32_t n = 0U;
    uint32_t ack_len = 0U;
    uint16_t pid;
    int rc;

    if (c == NULL || !c->connected || topic == NULL || qos > 1U) {
        return NET_ERR_PARAM;
    }
    pid = c->next_pid++;
    if (pid == 0U) {
        pid = c->next_pid++;
    }
    body[n++] = (uint8_t)(pid >> 8);
    body[n++] = (uint8_t)(pid & 0xFFU);
    if (!mqtt_put_str(body, sizeof(body), &n, topic)) {
        return NET_ERR_PARAM;
    }
    body[n++] = qos;

    rc = mqtt_send(c, MQTT_SUBSCRIBE, body, n);
    if (rc < 0) {
        return rc;
    }
    rc = mqtt_wait(c, MQTT_SUBACK, ack, sizeof(ack), &ack_len, 5000U);
    if (rc != NET_OK) {
        return rc;
    }
    /* 与 publish 一致：核对 packet id，避免把上一次残留/迟到的 SUBACK 当成功 */
    if (ack_len < 3U || ack[2] == 0x80U ||
        (uint16_t)(((uint16_t)ack[0] << 8) | ack[1]) != pid) {
        return NET_ERR_IO;
    }
    return NET_OK;
}

/*
 * 处理一个入站报文：读一帧并分发（PUBLISH 上抛回调，QoS1 自动回 PUBACK）。
 * 复用 client 内置 rx_buf，避免占用调用方任务栈。
 * 超时返回 NET_ERR_TIMEOUT（当前无数据，可继续轮询）；对端关闭返回
 * NET_ERR_CLOSED（此时 connected 已被清零）。
 * 并发：同一 client 不可在多任务中同时调用（读写共用流与缓冲）。
 */
int mqtt_poll(mqtt_client_t *c, uint32_t timeout_ms)
{
    uint8_t type;
    uint32_t len = 0U;
    int rc;

    if (c == NULL || !c->connected) {
        return NET_ERR_PARAM;
    }
    rc = mqtt_rx(c, &type, c->rx_buf, sizeof(c->rx_buf), &len, timeout_ms);
    if (rc != NET_OK) {
        return rc;
    }
    return mqtt_dispatch(c, type, c->rx_buf, len);
}

/*
 * 发送 PINGREQ 并等待 PINGRESP（固定 5s），用于维持 keepalive。
 * 超时或无应答返回相应错误码，调用方可据此判定链路已失效并重连；
 * 等待期间收到的 PUBLISH 仍会被正常分发。
 */
int mqtt_ping(mqtt_client_t *c)
{
    uint8_t body[2];
    uint32_t len = 0U;
    int rc;

    if (c == NULL || !c->connected) {
        return NET_ERR_PARAM;
    }
    rc = mqtt_send(c, MQTT_PINGREQ, NULL, 0U);
    if (rc < 0) {
        return rc;
    }
    return mqtt_wait(c, MQTT_PINGRESP, body, sizeof(body), &len, 5000U);
}

/*
 * 发送 DISCONNECT（不等待应答）后关闭流并清除连接标志。
 * 连接已断开时只关流；可重复调用，不依赖 connected 状态。
 */
int mqtt_disconnect(mqtt_client_t *c)
{
    if (c == NULL) {
        return NET_ERR_PARAM;
    }
    if (c->connected) {
        (void)mqtt_send(c, MQTT_DISCONNECT, NULL, 0U);
    }
    net_stream_close(&c->stream);
    c->connected = false;
    return NET_OK;
}

/* 查询连接状态；c 为 NULL 时返回 false，便于调用方省略判空 */
bool mqtt_is_connected(const mqtt_client_t *c)
{
    return (c != NULL && c->connected);
}

