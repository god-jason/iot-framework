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
