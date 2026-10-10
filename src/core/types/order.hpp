#pragma once
#include <cstdint>

struct alignas(16) Order {
    Order*   next;            // 8B: intrusive price level queue
    Order*   prev;            // 8B: intrusive price level queue
    uint64_t order_ref;       // 8B: unique order id
    uint32_t price;           // 4B: ITCH price
    uint32_t shares;          // 4B: ITCH shares
    uint16_t stock_locate;    // 2B: symbol locate ID
    char     side;            // 1B: 'B' or 'S'
    char     msg_type;        // 1B: 'A', 'F', 'E', 'C', 'X', 'D', 'U', etc.
    uint64_t timestamp_ns;    // 8B: nanosecond timestamp
    union {
        uint64_t new_order_ref; // 8B: for 'U' replace messages
        char     symbol[8];     // 8B: for 'R' directory messages
        struct {
            uint8_t printable;
            char    market_category;
            char    reserved[6];
        };
    };
    char     pad_[8];         // Align to 56/64
};

static_assert(sizeof(Order) == 56 || sizeof(Order) == 64, "Order size check");
