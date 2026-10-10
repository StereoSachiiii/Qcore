#pragma once
#include "../types/order.hpp"
#include <cstdint>
#include <cstring>
#include <array>
#ifdef _MSC_VER
#include <intrin.h>
#endif
#include <stdlib.h>

#include "../utils/compiler.hpp"

#if defined(_MSC_VER)
#define LIKELY(x) (x)
#else
#define LIKELY(x) __builtin_expect(!!(x), 1)
#endif



FORCE_INLINE uint16_t read_be16(const uint8_t* p) {
    uint16_t v;
    memcpy(&v, p, 2);
#if defined(_MSC_VER)
    return _byteswap_ushort(v);
#else
    return __builtin_bswap16(v);
#endif
}

FORCE_INLINE uint32_t read_be32(const uint8_t* p) {
    uint32_t v;
    memcpy(&v, p, 4);
#if defined(_MSC_VER)
    return _byteswap_ulong(v);
#else
    return __builtin_bswap32(v);
#endif
}

FORCE_INLINE uint64_t read_be64(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if defined(_MSC_VER)
    return _byteswap_uint64(v);
#else
    return __builtin_bswap64(v);
#endif
}

// 6-byte timestamp fast load: load 8 bytes, byteswap, and shift right by 16 bits
FORCE_INLINE uint64_t read_be48(const uint8_t* p) {
    uint64_t v;
    memcpy(&v, p, 8);
#if defined(_MSC_VER)
    return _byteswap_uint64(v) >> 16;
#else
    return __builtin_bswap64(v) >> 16;
#endif
}


FORCE_INLINE void parse_add_order(const uint8_t* data, Order& order) {
    order.msg_type = 'A';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
    order.side = data[19];
    order.shares = read_be32(&data[20]);
    // Stock is at data[24], but we dropped it from Order struct
    order.price = read_be32(&data[32]);
}

FORCE_INLINE void parse_add_order_mpid(const uint8_t* data, Order& order) {
    order.msg_type = 'F';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
    order.side = data[19];
    order.shares = read_be32(&data[20]);
    order.price = read_be32(&data[32]);
    // Attribution at data[36]
}

FORCE_INLINE void parse_order_executed(const uint8_t* data, Order& order) {
    order.msg_type = 'E';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
    order.shares = read_be32(&data[19]);
    // Match number at data[23]
}

FORCE_INLINE void parse_order_executed_with_price(const uint8_t* data, Order& order) {
    order.msg_type = 'C';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
    order.shares = read_be32(&data[19]);
    // Match number at data[23]
    order.printable = data[31];
    order.price = read_be32(&data[32]);
}

FORCE_INLINE void parse_order_cancel(const uint8_t* data, Order& order) {
    order.msg_type = 'X';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
    order.shares = read_be32(&data[19]);
}

FORCE_INLINE void parse_delete_order(const uint8_t* data, Order& order) {
    order.msg_type = 'D';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]);
}

FORCE_INLINE void parse_order_replace(const uint8_t* data, Order& order) {
    order.msg_type = 'U';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    order.order_ref = read_be64(&data[11]); // Original ref
    order.new_order_ref = read_be64(&data[19]);
    order.shares = read_be32(&data[27]);
    order.price = read_be32(&data[31]);
}

FORCE_INLINE void parse_stock_directory(const uint8_t* data, Order& order) {
    order.msg_type = 'R';
    order.stock_locate = read_be16(&data[1]);
    order.timestamp_ns = read_be48(&data[5]);
    memcpy(order.symbol, &data[11], 8);
    order.market_category = data[19];
}




class ITCHParser {
private:
    static std::array<bool, 65536> interest_mask_;

public:
    static void init() {
        interest_mask_.fill(true); // Default to true if no whitelist is used
    }

    static void set_interest(uint16_t locate, bool interest) {
        interest_mask_[locate] = interest;
    }

    static void clear_interest() {
        interest_mask_.fill(false);
    }

    FORCE_INLINE static bool parse(const uint8_t* data, Order& order) {
        uint8_t type = data[0];
        
        // Time ('T') messages have no locate and no orderbook effect
        if (type == 'T') [[unlikely]] return false;

        // Normal order messages have locate at offset 1; S, R, H are directory/system
        if (type != 'S' && type != 'R' && type != 'H') [[likely]] {
             uint16_t locate = read_be16(&data[1]);
             if (!interest_mask_[locate]) [[unlikely]] return false;
        }

        order.msg_type = 0; // Safety reset

        switch (type) {
            case 'A': parse_add_order(data, order); return true;
            case 'F': parse_add_order_mpid(data, order); return true;
            case 'E': parse_order_executed(data, order); return true;
            case 'C': parse_order_executed_with_price(data, order); return true;
            case 'X': parse_order_cancel(data, order); return true;
            case 'D': parse_delete_order(data, order); return true;
            case 'U': parse_order_replace(data, order); return true;
            case 'R': parse_stock_directory(data, order); return true;
            case 'S':
                order.msg_type = 'S';
                order.stock_locate = read_be16(&data[1]);
                return true;
            case 'P':
                order.msg_type = 'P';
                order.stock_locate = read_be16(&data[1]);
                order.shares = read_be32(&data[20]);
                order.price = read_be32(&data[32]);
                return true;
            case 'Q':
                order.msg_type = 'Q';
                order.stock_locate = read_be16(&data[1]);
                order.shares = read_be32(&data[20]);
                order.price = read_be32(&data[32]);
                return true;
            case 'B':
                order.msg_type = 'B';
                order.stock_locate = read_be16(&data[1]);
                return true;
            default:
                return false;
        }
    }
};

inline std::array<bool, 65536> ITCHParser::interest_mask_;

