/*
 * modbus_server.c - Modbus 服务端（从站）单实例实现
 *
 * 三部分：
 *   1) 实例生命周期（init/deinit/create/destroy）与地址/统计；
 *   2) 映射表请求处理（poll）；
 *   3) 字节流驱动（tick）与无状态回调接口（process）。
 */

#include "modbus_server.h"
#include "common.h"

#include "ros.h"
#include "libc/mem.h"

#include <string.h>

/* 批量访问区间的分块大小，限制单次栈上数组规模 */
#define MODBUS_MAP_CHUNK    32

/* 动态实例一次性分配的大小：实例 + 接收缓冲 + 发送缓冲（放在实例之后） */
#define MODBUS_SERVER_ALLOC_SIZE \
    (sizeof(modbus_server_t) + MODBUS_SERVER_RX_MAX + MODBUS_RTU_MAX_ADU)

/* ============================== 生命周期 ============================== */

/*
 * 在调用方内存上初始化实例（不分配任何内存）。
 * 只初始化映射表、地址与统计；io 可为 NULL，此时仅能使用 poll 处理整帧。
 * rx/tx 显式置空表示“无收发缓冲”，因此该实例不能交给 tick 驱动。
 * 返回 0 成功；MODBUS_ERR_PARAM 表示 srv 为空。
 */
int modbus_server_init(modbus_server_t *srv, stream_t *io, uint8_t address)
{
    if (srv == NULL) {
        return MODBUS_ERR_PARAM;
    }
    modbus_server_register_init(srv, address);
    srv->io = io;
    srv->rx = NULL;                         /* 无收发缓冲：仅支持 poll */
    srv->tx = NULL;
    return 0;
}

/*
 * 释放实例内部资源（映射表），不释放 srv 本身，可重复调用。
 * 同时清空 io/rx/tx，避免残留指针被后续 tick 使用；
 * 若实例是 create() 分配的，之后的 destroy() 仍以 srv 为块首地址释放。
 */
void modbus_server_deinit(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    modbus_server_register_deinit(srv);
    srv->io = NULL;
    srv->rx = NULL;
    srv->tx = NULL;
}

/*
 * 动态创建实例，并把 rx/tx 缓冲放在同一块内存中（紧跟实例尾部）。
 * 一次分配、一次释放，避免多块内存的碎片与配平问题。
 * 地址默认 1，调用方可用 modbus_server_set_address() 修改。
 * 返回实例指针；io 为空或内存不足返回 NULL。
 */
modbus_server_t *modbus_server_create(stream_t *io)
{
    modbus_server_t *srv;
    uint8_t *buf;

    if (io == NULL) {
        return NULL;
    }
    srv = (modbus_server_t *)calloc(1U, MODBUS_SERVER_ALLOC_SIZE);
    if (srv == NULL) {
        return NULL;
    }
    (void)modbus_server_init(srv, io, 1U);
    /* 收发缓冲紧跟在实例之后，与实例同块分配、同块释放 */
    buf = (uint8_t *)(srv + 1U);
    srv->rx = buf;
    srv->tx = buf + MODBUS_SERVER_RX_MAX;
    return srv;
}

/*
 * 销毁 create() 创建的实例：先释放映射表，再释放整块内存。
 * 因为整个分配块以 srv 为首地址，可直接传给 ros_mem_free；
 * 不关闭 io（流的所有权在调用方）。传 NULL 为空操作。
 */
void modbus_server_destroy(modbus_server_t *srv)
{
    if (srv == NULL) {
        return;
    }
    modbus_server_deinit(srv);
    free(srv);                      /* srv 为分配块首地址 */
}

/* ============================== 地址与统计 ============================== */

/*
 * 设置从站地址：合法范围为 0（广播）与 1..247。
 * 越界值被忽略（保持原值），避免产生一个永远不应答的“幽灵”地址；
 * 切换为 0 后仍执行写操作但不回复。
 */
void modbus_server_set_address(modbus_server_t *srv, uint8_t address)
{
    if (srv != NULL && address <= 247U) {
        srv->address = address;
    }
}

/* 读取本机地址；srv 为 NULL 返回 0 */
uint8_t modbus_server_address(const modbus_server_t *srv)
{
    return (srv != NULL) ? srv->address : 0U;
}

/* 累计收到的、地址匹配的请求数；srv 为 NULL 返回 0 */
uint32_t modbus_server_request_count(const modbus_server_t *srv)
{
    return (srv != NULL) ? srv->request_count : 0U;
}

/* 累计已生成的异常响应数（每个异常 PDU 计 1 次）；srv 为 NULL 返回 0 */
uint32_t modbus_server_exception_count(const modbus_server_t *srv)
{
    return (srv != NULL) ? srv->exception_count : 0U;
}

/* ============================== 映射表请求处理（poll） ============================== */

/* 生成异常 PDU 并累加异常计数，返回异常 PDU 长度（2）
 * 格式：[fc | 0x80][异常码]；out 至少可容纳 2 字节。 */
static uint32_t pdu_exception(modbus_server_t *srv, uint8_t fc, uint8_t code,
                              uint8_t *out)
{
    srv->exception_count++;
    out[0] = (uint8_t)(fc | 0x80U);
    out[1] = code;
    return 2U;
}

/* 读位区间：按位打包进响应 PDU
 * 请求：[fc][addr BE16][qty BE16]，qty 上限 2000（线圈/离散输入）；
 * 响应：[fc][byte_count][打包位...]，字节内低位对应较小地址。
 * 读数据按 64 个一组分块，限制单次栈上 values[] 的规模；
 * 返回响应 PDU 长度；0 表示请求长度不足或 out 容量不足（不回复）。 */
static uint32_t pdu_read_bits(modbus_server_t *srv, uint8_t fc,
                              const uint8_t *pdu, uint32_t pdu_len,
                              uint8_t *out, uint32_t capacity)
{
    modbus_reg_type_e type = (fc == MODBUS_FC_READ_COILS)
                             ? MODBUS_REG_COIL : MODBUS_REG_DISCRETE;
    modbus_reg_range_t *range;
    uint16_t addr;
    uint16_t qty;
    uint16_t done = 0U;
    uint32_t bytes;

    if (pdu_len < 5U) {
        return 0U;
    }
    addr = modbus_get_be16(&pdu[1]);
    qty = modbus_get_be16(&pdu[3]);
    if (qty == 0U || qty > 2000U) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
    }
    range = modbus_server_range_find(srv, type, addr, qty);
    if (range == NULL) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
    }
    bytes = modbus_bits_to_bytes(qty);
    if (capacity < 2U + bytes) {
        return 0U;
    }
    out[0] = fc;
    out[1] = (uint8_t)bytes;
    memset(&out[2], 0, bytes);

    while (done < qty) {
        uint32_t left = (uint32_t)qty - (uint32_t)done;
        uint16_t chunk = (uint16_t)((left > 64U) ? 64U : left);
        uint16_t i;
        uint16_t values[64];

        if (modbus_server_range_read(range, (uint16_t)(addr + done), chunk,
                                     values) != 0) {
            return pdu_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        /* 位打包：bit 序号 done+i，字节内低位优先 */
        for (i = 0U; i < chunk; i++) {
            if ((values[i] & 1U) != 0U) {
                uint16_t bit = (uint16_t)(done + i);

                out[2U + (bit >> 3)] |= (uint8_t)(1U << (bit & 7U));
            }
        }
        done = (uint16_t)(done + chunk);
    }
    return 2U + bytes;
}

/* 读寄存器区间：大端写入响应 PDU
 * 请求：[fc][addr BE16][qty BE16]，qty 上限 125；
 * 响应：[fc][byte_count = qty*2][寄存器 BE16...]。
 * values[125] 位于栈上（250 字节），与协议上限一一对应；
 * 返回响应 PDU 长度；0 表示请求长度不足或 out 容量不足（不回复）。 */
static uint32_t pdu_read_regs(modbus_server_t *srv, uint8_t fc,
                              const uint8_t *pdu, uint32_t pdu_len,
                              uint8_t *out, uint32_t capacity)
{
    modbus_reg_type_e type = (fc == MODBUS_FC_READ_HOLDING_REGS)
                             ? MODBUS_REG_HOLDING : MODBUS_REG_INPUT;
    modbus_reg_range_t *range;
    uint16_t addr;
    uint16_t qty;
    uint16_t i;
    uint16_t values[125];

    if (pdu_len < 5U) {
        return 0U;
    }
    addr = modbus_get_be16(&pdu[1]);
    qty = modbus_get_be16(&pdu[3]);
    if (qty == 0U || qty > 125U) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
    }
    range = modbus_server_range_find(srv, type, addr, qty);
    if (range == NULL) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
    }
    if (modbus_server_range_read(range, addr, qty, values) != 0) {
        return pdu_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
    }
    if (capacity < 2U + (uint32_t)qty * 2U) {
        return 0U;
    }
    out[0] = fc;
    out[1] = (uint8_t)(qty * 2U);
    for (i = 0U; i < qty; i++) {
        modbus_put_be16(&out[2U + (uint32_t)i * 2U], values[i]);
    }
    return 2U + (uint32_t)qty * 2U;
}

/* 写单点（线圈/寄存器）：成功时回显请求 PDU
 * 请求：[fc][addr BE16][value BE16]；FC05 只接受 0xFF00/0x0000，
 * 其它取值回异常码 03；FC06 接受任意 16 位值。
 * 成功响应按协议原样回显 5 字节请求 PDU。 */
static uint32_t pdu_write_single(modbus_server_t *srv, uint8_t fc,
                                 const uint8_t *pdu, uint32_t pdu_len,
                                 uint8_t *out, uint32_t capacity)
{
    modbus_reg_type_e type = (fc == MODBUS_FC_WRITE_SINGLE_COIL)
                             ? MODBUS_REG_COIL : MODBUS_REG_HOLDING;
    modbus_reg_range_t *range;
    uint16_t addr;
    uint16_t raw;
    uint16_t value;

    if (pdu_len < 5U) {
        return 0U;
    }
    addr = modbus_get_be16(&pdu[1]);
    raw = modbus_get_be16(&pdu[3]);
    if (fc == MODBUS_FC_WRITE_SINGLE_COIL) {
        if (raw != 0xFF00U && raw != 0x0000U) {
            return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
        }
        value = (raw == 0xFF00U) ? 1U : 0U;
    } else {
        value = raw;
    }
    range = modbus_server_range_find(srv, type, addr, 1U);
    if (range == NULL) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
    }
    if (modbus_server_range_write(range, addr, 1U, &value) != 0) {
        return pdu_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
    }
    if (capacity < 5U) {
        return 0U;
    }
    memcpy(out, pdu, 5U);
    return 5U;
}

/* 写多点（线圈/寄存器）：成功时回显 [fc][addr][qty]
 * 请求：[fc][addr BE16][qty BE16][byte_count][data...]；
 * FC0F 线圈按位打包（qty 上限 1968，byte_count=ceil(qty/8)）；
 * FC10 寄存器大端（qty 上限 123，byte_count=qty*2）。
 * byte_count 必须与 qty 推导值一致，否则回异常码 03；
 * 写入按 MODBUS_MAP_CHUNK 分块，避免大帧占用过多栈。 */
static uint32_t pdu_write_multi(modbus_server_t *srv, uint8_t fc,
                                const uint8_t *pdu, uint32_t pdu_len,
                                uint8_t *out, uint32_t capacity)
{
    bool is_coil = (fc == MODBUS_FC_WRITE_MULTI_COILS);
    modbus_reg_type_e type = is_coil ? MODBUS_REG_COIL : MODBUS_REG_HOLDING;
    modbus_reg_range_t *range;
    uint16_t addr;
    uint16_t qty;
    uint8_t byte_count;
    const uint8_t *vals;
    uint16_t done = 0U;

    if (pdu_len < 6U) {
        return 0U;
    }
    addr = modbus_get_be16(&pdu[1]);
    qty = modbus_get_be16(&pdu[3]);
    byte_count = pdu[5];
    if (qty == 0U || qty > (is_coil ? 1968U : 123U) ||
        byte_count != (is_coil ? (uint8_t)modbus_bits_to_bytes(qty)
                               : (uint8_t)(qty * 2U)) ||
        pdu_len < 6U + (uint32_t)byte_count) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
    }
    range = modbus_server_range_find(srv, type, addr, qty);
    if (range == NULL) {
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
    }
    vals = &pdu[6];

    while (done < qty) {
        uint16_t chunk = (uint16_t)((qty - done) > MODBUS_MAP_CHUNK
                                    ? MODBUS_MAP_CHUNK : (qty - done));
        uint16_t i;
        uint16_t values[MODBUS_MAP_CHUNK];

        for (i = 0U; i < chunk; i++) {
            uint16_t bit = (uint16_t)(done + i);

            if (is_coil) {
                values[i] = (vals[bit >> 3] >> (bit & 7U)) & 1U;
            } else {
                values[i] = modbus_get_be16(&vals[(uint32_t)bit * 2U]);
            }
        }
        if (modbus_server_range_write(range, (uint16_t)(addr + done), chunk,
                                      values) != 0) {
            return pdu_exception(srv, fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        done = (uint16_t)(done + chunk);
    }
    if (capacity < 5U) {
        return 0U;
    }
    out[0] = fc;
    modbus_put_be16(&out[1], addr);
    modbus_put_be16(&out[3], qty);
    return 5U;
}

/* 按功能码处理请求 PDU，返回响应 PDU 长度（0 = 不回复）
 * 未识别的功能码回异常码 01（非法功能）；
 * capacity 至少 2 字节才可能生成异常响应。
 * 所有分支均不修改请求 PDU，响应写入 out。 */
static uint32_t pdu_handle(modbus_server_t *srv, const uint8_t *pdu,
                           uint32_t pdu_len, uint8_t *out, uint32_t capacity)
{
    uint8_t fc;

    if (pdu_len < 2U) {
        return 0U;
    }
    if (capacity < 2U) {
        return 0U;                      /* 至少容纳异常响应 */
    }
    fc = pdu[0];

    switch (fc) {
    case MODBUS_FC_READ_COILS:
    case MODBUS_FC_READ_DISCRETE_INPUTS:
        return pdu_read_bits(srv, fc, pdu, pdu_len, out, capacity);
    case MODBUS_FC_READ_HOLDING_REGS:
    case MODBUS_FC_READ_INPUT_REGS:
        return pdu_read_regs(srv, fc, pdu, pdu_len, out, capacity);
    case MODBUS_FC_WRITE_SINGLE_COIL:
    case MODBUS_FC_WRITE_SINGLE_REG:
        return pdu_write_single(srv, fc, pdu, pdu_len, out, capacity);
    case MODBUS_FC_WRITE_MULTI_COILS:
    case MODBUS_FC_WRITE_MULTI_REGS:
        return pdu_write_multi(srv, fc, pdu, pdu_len, out, capacity);
    default:
        return pdu_exception(srv, fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
    }
}

/*
 * 处理一条完整的 RTU ADU（映射表路径）。
 *
 * 流程：解帧（校验长度/CRC）-> 地址过滤（0 广播或本机）-> 功能码分发
 * -> 区间读写 -> 组响应（1 字节地址 + PDU + CRC 低字节在前）。
 *
 * 响应 PDU 直接写在 out+1 处，省掉临时缓冲与一次拷贝；
 * 因此要求 out_capacity >= 1 + 2 + 2（地址 + 最短异常 PDU + CRC）。
 * 广播地址（srv->address == 0）时执行请求但不产生响应，out_len 置 0。
 *
 * 返回 0 成功；MODBUS_ERR_PARAM/FRAME/RANGE 表示不应回复
 * （缓冲不足、帧非法、非本机地址等）。
 */
int modbus_server_poll(modbus_server_t *srv, const uint8_t *in, uint32_t in_len,
                       uint8_t *out, uint32_t out_capacity, uint32_t *out_len)
{
    uint8_t addr;
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint32_t resp_len;
    int r;

    if (srv == NULL || in == NULL || out == NULL || out_len == NULL) {
        return MODBUS_ERR_PARAM;
    }
    r = modbus_unframe_adu(&addr, in, in_len, &pdu, &pdu_len);
    if (r != 0) {
        return MODBUS_ERR_FRAME;
    }
    if (srv->address != 0U && addr != srv->address) {
        return MODBUS_ERR_RANGE;        /* 非本机地址，不回复 */
    }

    srv->request_count++;
    if (out_capacity < 1U + 2U + 2U) {
        return MODBUS_ERR_PARAM;
    }
    /* PDU 直接写在最终 RTU 帧的数据区，省掉临时缓冲与一次拷贝 */
    resp_len = pdu_handle(srv, pdu, pdu_len, out + 1U, out_capacity - 3U);
    if (resp_len == 0U) {
        return MODBUS_ERR_FRAME;
    }
    if (srv->address == 0U) {           /* 广播：处理但不回复 */
        *out_len = 0U;
        return 0;
    }

    {
        uint16_t crc;

        out[0] = srv->address;
        crc = modbus_crc16(out, 1U + resp_len);
        out[1U + resp_len] = (uint8_t)(crc & 0xFFU);
        out[2U + resp_len] = (uint8_t)(crc >> 8);
        *out_len = 1U + resp_len + 2U;
    }
    return 0;
}

/* ============================== 字节流驱动（tick） ============================== */

/*
 * 非阻塞驱动一次：把流中已就绪的字节收进 rx，按帧间静默（gap_ms）判帧，
 * 处理完整帧并把响应写回流。
 *
 * 关键点：
 *   - rx 满时丢弃当前内容重新组帧，避免超长帧永久卡死接收；
 *   - 帧间静默未到直接返回 0，保证本函数不会阻塞调用任务；
 *   - 仅在 rx_len >= 4（最短 ADU）时才尝试解帧；
 *   - 写失败视为链路错误，清空接收状态避免半帧残留。
 *
 * 返回 0（无完整帧或处理完成）/ MODBUS_ERR_PARAM（实例无流或无缓冲）
 * / MODBUS_ERR_TRANSPORT（流读写出错）。
 * 并发：同一实例不可在多任务中同时调用（无锁）。
 */
int modbus_server_tick(modbus_server_t *srv)
{
    if (srv == NULL || srv->io == NULL || srv->rx == NULL || srv->tx == NULL) {
        return MODBUS_ERR_PARAM;
    }

    /* 1) 取走流中已就绪的字节（不等待） */
    for (;;) {
        uint32_t room = MODBUS_SERVER_RX_MAX - srv->rx_len;
        int n;

        if (room == 0U) {
            /* 超长帧：丢弃当前内容，重新组帧 */
            srv->rx_len = 0U;
            room = MODBUS_SERVER_RX_MAX;
        }
        n = stream_read(srv->io, srv->rx + srv->rx_len, room, STREAM_NO_WAIT);
        if (n < 0) {
            srv->rx_len = 0U;
            return MODBUS_ERR_TRANSPORT;
        }
        if (n == 0) {
            break;
        }
        srv->rx_len += (uint32_t)n;
        srv->rx_last_ms = ros_tick_get();
        if (srv->rx_len >= MODBUS_SERVER_RX_MAX) {
            break;                      /* 缓冲已满，等静默后处理 */
        }
    }

    /* 2) 帧间静默达到阈值即认为一帧结束 */
    if (srv->rx_len == 0U ||
        (ros_tick_get() - srv->rx_last_ms) < srv->gap_ms) {
        return 0;
    }

    /* 3) 解帧/处理；非法帧或非本机地址直接丢弃 */
    if (srv->rx_len >= 4U) {
        uint32_t out_len = 0U;

        if (modbus_server_poll(srv, srv->rx, srv->rx_len,
                               srv->tx, MODBUS_RTU_MAX_ADU, &out_len) == 0 &&
            out_len > 0U) {
            if (stream_write(srv->io, srv->tx, out_len) != (int)out_len) {
                srv->rx_len = 0U;
                return MODBUS_ERR_TRANSPORT;
            }
        }
    }
    srv->rx_len = 0U;
    return 0;
}

/* ============================== 回调接口（无实例状态） ============================== */

/* 构造异常响应 PDU：[fc|0x80][异常码]，返回固定长度 2
 * 与 pdu_exception 的区别：无实例状态，不累加异常计数。 */
static uint32_t iface_exception(uint8_t fc, uint8_t code, uint8_t *out)
{
    out[0] = (uint8_t)(fc | 0x80U);
    out[1] = code;
    return 2U;
}

/* 读类功能码：由应用回调直接提供数据
 * 请求：[fc][addr BE16][qty BE16]；数量上限：线圈/离散 2000，寄存器 125。
 * 位类响应 [fc][byte_count][打包位]，寄存器类响应 [fc][byte_count][BE16...]。
 * 回调未注册回异常码 01；回调返回非 0 按“地址非法”回异常码 02。
 * bits/regs 为调用方提供的临时缓冲（需分别容纳 256 字节 / 125 个 uint16）。
 * 返回响应 PDU 长度；0 表示请求长度或 out 容量不足（不回复）。 */
static uint32_t iface_read(const modbus_server_if_t *iface, uint8_t fc,
                           const uint8_t *pdu, uint32_t pdu_len,
                           uint8_t *out, uint32_t capacity,
                           uint8_t *bits, uint16_t *regs)
{
    uint16_t addr = modbus_get_be16(&pdu[1]);
    uint16_t count;
    uint16_t limit;
    uint32_t bytes;
    uint32_t i;

    if (pdu_len < 5U) {
        return 0U;
    }
    count = modbus_get_be16(&pdu[3]);
    limit = ((fc == MODBUS_FC_READ_COILS) ||
             (fc == MODBUS_FC_READ_DISCRETE_INPUTS)) ? 2000U : 125U;
    if (count == 0U || count > limit) {
        return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
    }

    if (fc == MODBUS_FC_READ_COILS || fc == MODBUS_FC_READ_DISCRETE_INPUTS) {
        modbus_read_bits_fn rb = (fc == MODBUS_FC_READ_COILS)
                                     ? iface->read_coils : iface->read_discrete;

        if (rb == NULL) {
            return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
        }
        if (rb(addr, count, bits, iface->user) != 0) {
            return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        bytes = modbus_bits_to_bytes(count);
        if (capacity < 2U + bytes) {
            return 0U;
        }
        out[0] = fc;
        out[1] = (uint8_t)bytes;
        for (i = 0U; i < bytes; i++) {
            out[2U + i] = bits[i];
        }
        return 2U + bytes;
    }

    {
        modbus_read_regs_fn rr = (fc == MODBUS_FC_READ_HOLDING_REGS)
                                     ? iface->read_holding : iface->read_input;

        if (rr == NULL) {
            return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
        }
        if (rr(addr, count, regs, iface->user) != 0) {
            return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_ADDR, out);
        }
        bytes = (uint32_t)count * 2U;
        if (capacity < 2U + bytes) {
            return 0U;
        }
        out[0] = fc;
        out[1] = (uint8_t)bytes;
        for (i = 0U; i < count; i++) {
            modbus_put_be16(&out[2U + i * 2U], regs[i]);
        }
        return 2U + bytes;
    }
}

/* 写类功能码：成功时回显（单点回显 PDU，多点回显 [fc][addr][qty]）
 * 多点线圈按位打包（qty<=1968）；多点寄存器强制 byte_count==qty*2 且为偶数。
 * 回调缺失回异常码 01，回调返回非 0 回异常码 04（从站执行失败）。
 * regs 仅在 FC10 路径使用，由调用方提供（至少 125 个 uint16）。
 * 返回响应 PDU 长度；0 表示请求或 out 容量不合法（不回复）。 */
static uint32_t iface_write(const modbus_server_if_t *iface, uint8_t fc,
                            const uint8_t *pdu, uint32_t pdu_len,
                            uint8_t *out, uint32_t capacity, uint16_t *regs)
{
    uint16_t addr = modbus_get_be16(&pdu[1]);

    if (fc == MODBUS_FC_WRITE_SINGLE_COIL || fc == MODBUS_FC_WRITE_SINGLE_REG) {
        int ok;

        if (pdu_len < 5U || pdu_len > capacity) {
            return 0U;
        }
        if (fc == MODBUS_FC_WRITE_SINGLE_COIL) {
            uint8_t bit;
            uint16_t raw = modbus_get_be16(&pdu[3]);

            if (iface->write_coils == NULL) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            if (raw != 0xFF00U && raw != 0x0000U) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            bit = (raw == 0xFF00U) ? 1U : 0U;
            ok = iface->write_coils(addr, &bit, 1U, iface->user);
        } else {
            uint16_t value;

            if (iface->write_regs == NULL) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            value = modbus_get_be16(&pdu[3]);
            ok = iface->write_regs(addr, &value, 1U, iface->user);
        }
        if (ok != 0) {
            return iface_exception(fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        memcpy(out, pdu, pdu_len);
        return pdu_len;
    }

    {
        bool is_coil = (fc == MODBUS_FC_WRITE_MULTI_COILS);
        uint8_t byte_count;
        uint16_t qty;
        const uint8_t *vals;
        int ok;

        if (pdu_len < 6U) {
            return 0U;
        }
        qty = modbus_get_be16(&pdu[3]);
        byte_count = pdu[5];
        vals = &pdu[6];

        if (is_coil) {
            if (qty == 0U || qty > 1968U ||
                byte_count != modbus_bits_to_bytes(qty) ||
                pdu_len < 6U + (uint32_t)byte_count) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            if (iface->write_coils == NULL) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            ok = iface->write_coils(addr, vals, qty, iface->user);
        } else {
            uint16_t count = (uint16_t)(byte_count / 2U);
            uint32_t i;

            if (qty == 0U || qty > 123U || count != qty ||
                (byte_count & 1U) != 0U ||
                pdu_len < 6U + (uint32_t)byte_count) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_DATA_VALUE, out);
            }
            if (iface->write_regs == NULL) {
                return iface_exception(fc, MODBUS_EX_ILLEGAL_FUNCTION, out);
            }
            for (i = 0U; i < count; i++) {
                regs[i] = modbus_get_be16(&vals[i * 2U]);
            }
            ok = iface->write_regs(addr, regs, count, iface->user);
        }
        if (ok != 0) {
            return iface_exception(fc, MODBUS_EX_DEVICE_FAILURE, out);
        }
        if (capacity < 5U) {
            return 0U;
        }
        out[0] = fc;
        modbus_put_be16(&out[1], addr);
        modbus_put_be16(&out[3], qty);
        return 5U;
    }
}

/*
 * 无实例状态的一次性请求处理：解析一条 RTU ADU 并生成响应 ADU。
 * 与 modbus_server_poll 的差异：数据源由 iface 回调直接提供，
 * 无需事先注册区间；地址必须与 slave 完全一致（不支持广播）。
 * ADU 组成：[slave][PDU][crc_lo crc_hi]。
 * 返回 0 成功（out_len 为响应长度）；负值为错误码，调用方不应发送响应。
 * 并发：无共享状态，可多任务并发调用（回调自身需保证线程安全）。
 */
int modbus_server_process(uint8_t slave, const modbus_server_if_t *iface,
                          const uint8_t *adu, uint32_t len,
                          uint8_t *out, uint32_t capacity, uint32_t *out_len)
{
    /* bits/regs 不会同时使用：合并后单帧栈占用约 256B */
    union {
        uint8_t  bits[256];
        uint16_t regs[125];
    } buf;
    uint8_t s;
    const uint8_t *pdu;
    uint32_t pdu_len;
    uint32_t resp_len;
    int r;

    if (iface == NULL || adu == NULL || out == NULL || out_len == NULL) {
        return MODBUS_ERR_PARAM;
    }
    r = modbus_unframe_adu(&s, adu, len, &pdu, &pdu_len);
    if (r != 0) {
        return r;
    }
    if (s != slave) {
        return MODBUS_ERR_RANGE;        /* 不是本机地址，不回复 */
    }
    if (pdu_len < 2U) {
        return MODBUS_ERR_FRAME;
    }
    if (capacity < 1U + 2U + 2U) {
        return MODBUS_ERR_PARAM;        /* 至少容纳异常响应 */
    }

    switch (pdu[0]) {
    case MODBUS_FC_READ_COILS:
    case MODBUS_FC_READ_DISCRETE_INPUTS:
    case MODBUS_FC_READ_HOLDING_REGS:
    case MODBUS_FC_READ_INPUT_REGS:
        resp_len = iface_read(iface, pdu[0], pdu, pdu_len,
                              out + 1U, capacity - 3U, buf.bits, buf.regs);
        break;
    case MODBUS_FC_WRITE_SINGLE_COIL:
    case MODBUS_FC_WRITE_SINGLE_REG:
    case MODBUS_FC_WRITE_MULTI_COILS:
    case MODBUS_FC_WRITE_MULTI_REGS:
        resp_len = iface_write(iface, pdu[0], pdu, pdu_len,
                               out + 1U, capacity - 3U, buf.regs);
        break;
    default:
        resp_len = iface_exception(pdu[0], MODBUS_EX_ILLEGAL_FUNCTION, out + 1U);
        break;
    }
    if (resp_len == 0U) {
        return MODBUS_ERR_FRAME;
    }

    {
        uint16_t crc;

        out[0] = slave;
        crc = modbus_crc16(out, 1U + resp_len);
        out[1U + resp_len] = (uint8_t)(crc & 0xFFU);
        out[2U + resp_len] = (uint8_t)(crc >> 8);
        *out_len = 1U + resp_len + 2U;
    }
    return 0;
}
