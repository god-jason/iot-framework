/*
 * thing_link.c - 链路枚举名字表
 */

#include "thing_link.h"

static const st_enum_item_t s_parity_items[] = {
    { "none", LINK_PARITY_NONE },
    { "N", LINK_PARITY_NONE },
    { "even", LINK_PARITY_EVEN },
    { "E", LINK_PARITY_EVEN },
    { "odd", LINK_PARITY_ODD },
    { "O", LINK_PARITY_ODD },
};
const st_enum_t link_parity_enum = {
    s_parity_items, (uint16_t)(sizeof(s_parity_items) / sizeof(s_parity_items[0]))
};

/* 协议类型名字表（JSON 字符串 ↔ LINK_PROTO_*） */
static const st_enum_item_t s_protocol_items[] = {
    { "none", LINK_PROTO_NONE },
    { "modbus", LINK_PROTO_MODBUS },
    { "dlt645", LINK_PROTO_DLT645 },
    { "cjt188", LINK_PROTO_CJT188 },
};
const st_enum_t link_protocol_enum = {
    s_protocol_items,
    (uint16_t)(sizeof(s_protocol_items) / sizeof(s_protocol_items[0]))
};
